use crate::helpers::*;
use crate::libs;
use inkwell::context::Context;
use inkwell::module::Linkage;
use inkwell::values::{CallSiteValue, InstructionOpcode};
use sha2::{Digest, Sha256};
use std::path::PathBuf;
use std::process::ExitCode;
use tplc_codegen::llvm_emit::{
    emit_bitcode, emit_library_for_target, emit_object, emit_program_for_target, host_triple,
    set_target, target_machine,
};
use tplc_mir::desc;
use tplc_mir::ir::{AtRegion, IoBind, Pou, PouKind, Prov};
use tplc_pkg::format::SectionType;
use tplc_pkg::writer::PackageWriter;

/* Per-invocation build scratch dir.  This used to be the fixed path
/tmp/tplcc_build shared by every tplcc process — under parallel
test/build loads concurrent invocations overwrote each other's
prog.o/libtplc_rt.a mid-link ("failed to open object file") or,
worse, silently packaged a neighbor's object.  pid+nanos is unique
among concurrent processes; the drop guard removes the debris on
normal returns (failure paths that process::exit leave it, which
aids debugging). */
struct BuildTmp(PathBuf);
impl BuildTmp {
    fn new() -> Self {
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.subsec_nanos())
            .unwrap_or(0);
        let dir =
            std::env::temp_dir().join(format!("tplcc_build_{}_{}", std::process::id(), nanos));
        std::fs::create_dir_all(&dir).unwrap();
        Self(dir)
    }
}
impl std::ops::Deref for BuildTmp {
    type Target = PathBuf;
    fn deref(&self) -> &PathBuf {
        &self.0
    }
}
impl Drop for BuildTmp {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

/// A compatible library package's precompiled artifacts. Bitcode is
/// still linked into the package's retained IR (simulation/retargeting
/// consume a complete module); the relocatable object is used only for
/// native linking, avoiding a second backend compilation of unchanged
/// library bodies.
struct PrecompiledLib {
    path: String,
    bitcode: Vec<u8>,
    object: Option<Vec<u8>>,
}

/// Link precompiled library bitcode into `llmod` and drop unreferenced
/// library POUs. Used both for the legacy whole-module path and for the
/// package bitcode companion of object-linked native builds.
fn link_library_bitcode(
    llmod: &inkwell::module::Module<'_>,
    libs: &[PrecompiledLib],
    triple: &str,
) -> Result<(), String> {
    for lib in libs {
        let buf = inkwell::memory_buffer::MemoryBuffer::create_from_memory_range_copy(
            lib.bitcode.as_slice(), "tplc_lib",
        );
        let libm = inkwell::module::Module::parse_bitcode_from_buffer(&buf, llmod.get_context())
            .map_err(|e| format!("{}: library bitcode parse: {e:?}", lib.path))?;
        /* Duplicate definitions (tplc_abi_version, or a POU the
        program/an earlier lib already defines — e.g. two library
        packages that each baked in a shared dep) would fail the
        link as multiply-defined. Privatize+rename the incoming
        copy: lib-internal call sites retarget it automatically,
        and a same-source POU is layout-compatible by construction
        so the private duplicate is code-identical. */
        let prog_defs: std::collections::HashSet<String> = llmod
            .get_functions()
            .filter(|f| f.get_first_basic_block().is_some())
            .filter_map(|f| f.get_name().to_str().ok().map(|s| s.to_string()))
            .collect();
        let lib_fns: Vec<_> = libm.get_functions().collect();
        for f in lib_fns {
            if f.get_first_basic_block().is_none() {
                continue;
            }
            let Ok(n) = f.get_name().to_str() else {
                continue;
            };
            if prog_defs.contains(n) {
                f.set_linkage(Linkage::Private);
                let mut uniq = format!("{n}.libdup");
                while llmod.get_function(&uniq).is_some() || libm.get_function(&uniq).is_some() {
                    uniq.push('x');
                }
                /* FunctionValue lacks set_name in inkwell 0.9 —
                FFI directly; renaming updates lib-internal use
                sites automatically. */
                unsafe {
                    inkwell::llvm_sys::core::LLVMSetValueName2(
                        inkwell::values::AsValueRef::as_value_ref(&f),
                        uniq.as_ptr().cast(),
                        uniq.len(),
                    );
                }
            }
        }
        llmod
            .link_in_module(libm)
            .map_err(|e| format!("{}: library bitcode link: {e:?}", lib.path))?;
    }
    /* Internalize every defined __tplc_* function so unreferenced
    library POUs die in globaldce — the exports map already hides
    them at .so level; this removes the code outright. */
    for f in llmod.get_functions() {
        let n = f.get_name().to_str().unwrap_or_default();
        if n.starts_with("__tplc_") && f.get_first_basic_block().is_some() {
            f.set_linkage(Linkage::Internal);
        }
    }
    let tm = target_machine(triple)?;
    llmod
        .run_passes(
            "globaldce",
            &tm,
            inkwell::passes::PassBuilderOptions::create(),
        )
        .map_err(|e| format!("globaldce: {e:?}"))?;
    Ok(())
}

/// Defined and undefined `__tplc_pou_*` symbols in a relocatable object.
/// This is the small ELF symtab read needed here; keeping it in-process
/// avoids two process spawns per library on every application build.
fn scan_object_pou_symbols(
    obj: &[u8],
) -> Result<(Vec<String>, std::collections::HashSet<String>), String> {
    fn ru16(d: &[u8], o: usize) -> Result<u16, String> {
        d.get(o..o + 2)
            .map(|b| u16::from_le_bytes(b.try_into().unwrap()))
            .ok_or_else(|| "truncated ELF u16".to_string())
    }
    fn ru32(d: &[u8], o: usize) -> Result<u32, String> {
        d.get(o..o + 4)
            .map(|b| u32::from_le_bytes(b.try_into().unwrap()))
            .ok_or_else(|| "truncated ELF u32".to_string())
    }
    fn ru64(d: &[u8], o: usize) -> Result<u64, String> {
        d.get(o..o + 8)
            .map(|b| u64::from_le_bytes(b.try_into().unwrap()))
            .ok_or_else(|| "truncated ELF u64".to_string())
    }
    if obj.len() < 52 || obj[..4] != [0x7f, b'E', b'L', b'F'] {
        return Err("library target object is not an ELF object".into());
    }
    if obj[5] != 1 {
        return Err("only little-endian ELF objects are supported".into());
    }
    let is64 = match obj[4] {
        1 => false,
        2 => true,
        _ => return Err("bad ELF class".into()),
    };
    let (shoff, shentsize, shnum) = if is64 {
        if obj.len() < 64 {
            return Err("truncated ELF64 header".into());
        }
        (
            ru64(obj, 40)? as usize,
            ru16(obj, 58)? as usize,
            ru16(obj, 60)? as usize,
        )
    } else {
        (
            ru32(obj, 32)? as usize,
            ru16(obj, 46)? as usize,
            ru16(obj, 48)? as usize,
        )
    };
    if shoff == 0 || shnum == 0 || shentsize == 0 {
        return Err("ELF object has no section table".into());
    }
    struct Sec {
        sh_type: u32,
        link: usize,
        offset: usize,
        size: usize,
        entsize: usize,
    }
    let mut secs = Vec::with_capacity(shnum);
    for i in 0..shnum {
        let o = shoff
            .checked_add(
                i.checked_mul(shentsize)
                    .ok_or_else(|| "ELF section index overflow".to_string())?,
            )
            .ok_or_else(|| "ELF section offset overflow".to_string())?;
        let (sh_type, link, offset, size, entsize) = if is64 {
            (
                ru32(obj, o + 4)?,
                ru32(obj, o + 40)? as usize,
                ru64(obj, o + 24)? as usize,
                ru64(obj, o + 32)? as usize,
                ru64(obj, o + 56)? as usize,
            )
        } else {
            (
                ru32(obj, o + 4)?,
                ru32(obj, o + 24)? as usize,
                ru32(obj, o + 16)? as usize,
                ru32(obj, o + 20)? as usize,
                ru32(obj, o + 36)? as usize,
            )
        };
        secs.push(Sec {
            sh_type,
            link,
            offset,
            size,
            entsize,
        });
    }
    const SHT_SYMTAB: u32 = 2;
    let symsec = secs
        .iter()
        .find(|s| s.sh_type == SHT_SYMTAB)
        .ok_or_else(|| "ELF object has no symbol table".to_string())?;
    let strsec = secs
        .get(symsec.link)
        .ok_or_else(|| "ELF symbol string table index out of range".to_string())?;
    let sym_end = symsec
        .offset
        .checked_add(symsec.size)
        .ok_or_else(|| "ELF symbol table overflow".to_string())?;
    let str_end = strsec
        .offset
        .checked_add(strsec.size)
        .ok_or_else(|| "ELF string table overflow".to_string())?;
    if sym_end > obj.len() || str_end > obj.len() {
        return Err("ELF symbol/string table out of bounds".into());
    }
    let entsize = symsec.entsize.max(if is64 { 24 } else { 16 });
    if entsize == 0 {
        return Err("ELF symbol table has zero entsize".into());
    }
    let mut defined = Vec::new();
    let mut undefined = std::collections::HashSet::new();
    for off in (symsec.offset..sym_end).step_by(entsize) {
        if off + entsize > sym_end {
            break;
        }
        let (name_off, shndx) = if is64 {
            (ru32(obj, off)? as usize, ru16(obj, off + 6)?)
        } else {
            (ru32(obj, off)? as usize, ru16(obj, off + 14)?)
        };
        if name_off == 0 {
            continue;
        }
        let name_start = strsec
            .offset
            .checked_add(name_off)
            .ok_or_else(|| "ELF symbol name overflow".to_string())?;
        if name_start >= str_end {
            return Err("ELF symbol name out of bounds".into());
        }
        let name_end = obj[name_start..str_end]
            .iter()
            .position(|b| *b == 0)
            .map(|n| name_start + n)
            .ok_or_else(|| "unterminated ELF symbol name".to_string())?;
        let name = std::str::from_utf8(&obj[name_start..name_end])
            .map_err(|_| "non-utf8 ELF symbol name".to_string())?;
        if !name.starts_with("__tplc_pou_") {
            continue;
        }
        if shndx == 0 {
            undefined.insert(name.to_string());
        } else {
            defined.push(name.to_string());
        }
    }
    Ok((defined, undefined))
}

/// Extract and normalize library objects for direct native linking.
///
/// Every POU not needed outside its own object is localized. This keeps
/// duplicate baked-in helper POUs from colliding and preserves each
/// library's internal implementation, while the first library in link
/// order exports the symbols actually referenced by the program or by
/// another library object. `tplc_abi_version` is localized for the same
/// reason (old library objects carry a strong definition).
fn prepare_library_objects(
    tmp: &std::path::Path,
    llmod: &inkwell::module::Module<'_>,
    libs: &[PrecompiledLib],
) -> Result<Vec<PathBuf>, String> {
    /* Seed the closure with POU symbols actually called by the
    application/module bodies. Library extern declarations exist for
    every visible library API, whether or not the program uses it;
    treating declarations as roots would link every passed library even
    when unreferenced. */
    let mut queue: Vec<String> = Vec::new();
    let mut queued: std::collections::HashSet<String> = std::collections::HashSet::new();
    let mut app_defined: std::collections::HashSet<String> = std::collections::HashSet::new();
    for f in llmod.get_functions() {
        if let Ok(n) = f.get_name().to_str() {
            if f.get_first_basic_block().is_some() && n.starts_with("__tplc_pou_") {
                app_defined.insert(n.to_string());
            }
        }
        if f.get_first_basic_block().is_none() {
            continue;
        }
        for bb in f.get_basic_block_iter() {
            for ins in bb.get_instructions() {
                if ins.get_opcode() != InstructionOpcode::Call {
                    continue;
                }
                let Ok(call) = CallSiteValue::try_from(ins) else {
                    continue;
                };
                let Some(callee) = call.get_called_fn_value() else {
                    continue;
                };
                if callee.get_first_basic_block().is_some() {
                    continue;
                }
                let Ok(name) = callee.get_name().to_str() else {
                    continue;
                };
                if name.starts_with("__tplc_pou_") && queued.insert(name.to_string()) {
                    queue.push(name.to_string());
                }
            }
        }
    }

    struct ScannedLib {
        input: PathBuf,
        defined: Vec<String>,
        undefined: std::collections::HashSet<String>,
    }
    let mut scanned = Vec::new();
    for (i, lib) in libs.iter().enumerate() {
        let input = tmp.join(format!("lib{i}.o"));
        let obj = lib
            .object
            .as_ref()
            .ok_or_else(|| format!("{}: missing library target object", lib.path))?;
        std::fs::write(&input, obj).map_err(|e| format!("write {}: {e}", input.display()))?;
        let (defined, undefined) = scan_object_pou_symbols(obj)?;
        scanned.push(ScannedLib {
            input,
            defined,
            undefined,
        });
    }

    /* Objects are explicit linker inputs, not archive members: including
    one pulls in all of its undefined references. Compute the provider
    closure before objcopy so wholly unreferenced libraries are omitted
    rather than accidentally imposing their dependencies on the link.
    When several objects define the same helper POU, the first provider
    in --lib order exports it; the others keep a local copy for their
    own internal calls. */
    let mut included: std::collections::HashSet<usize> = std::collections::HashSet::new();
    let mut providers: std::collections::HashMap<String, usize> = std::collections::HashMap::new();
    let mut qi = 0;
    while qi < queue.len() {
        let sym = queue[qi].clone();
        qi += 1;
        if app_defined.contains(&sym) || providers.contains_key(&sym) {
            continue;
        }
        let provider = scanned
            .iter()
            .enumerate()
            .find(|(i, s)| included.contains(i) && s.defined.iter().any(|d| d == &sym))
            .map(|(i, _)| i)
            .or_else(|| {
                scanned
                    .iter()
                    .enumerate()
                    .find(|(_, s)| s.defined.iter().any(|d| d == &sym))
                    .map(|(i, _)| i)
            });
        let Some(provider) = provider else {
            continue;
        };
        providers.insert(sym, provider);
        if included.insert(provider) {
            for dep in &scanned[provider].undefined {
                if !app_defined.contains(dep) && queued.insert(dep.clone()) {
                    queue.push(dep.clone());
                }
            }
        }
    }

    let mut out_paths = Vec::new();
    for (i, scan) in scanned.iter().enumerate() {
        if !included.contains(&i) {
            continue;
        }
        let mut exports = std::collections::HashSet::new();
        for sym in &scan.defined {
            if providers.get(sym) == Some(&i) {
                exports.insert(sym.clone());
            }
        }
        let output = scan.input.with_extension("link.o");
        let mut cmd = std::process::Command::new("objcopy");
        cmd.arg("--localize-symbol=tplc_abi_version");
        for sym in &scan.defined {
            if !exports.contains(sym) {
                cmd.arg(format!("--localize-symbol={sym}"));
            }
        }
        let out = cmd
            .arg(&scan.input)
            .arg(&output)
            .output()
            .map_err(|e| format!("objcopy {}: {e}", scan.input.display()))?;
        if !out.status.success() {
            return Err(format!(
                "objcopy {}: {}",
                scan.input.display(),
                String::from_utf8_lossy(&out.stderr)
            ));
        }
        out_paths.push(output);
    }
    Ok(out_paths)
}

/// FB type names referenced by any POU interface/GVL that neither the
/// module declares nor the compiler builtins provide. Sema validates
/// top-level variables but does not deeply resolve member types inside
/// FB declarations — exactly the gap that used to surface as
/// `panicked: unknown FB type` in the layout pass.
fn unresolved_fb_types(module: &tplc_mir::ir::Module) -> Vec<String> {
    use tplc_mir::ir::{PouKind, Type, VarKind};
    let mut declared: std::collections::HashSet<String> = module
        .pous
        .iter()
        .filter(|p| p.kind == PouKind::FunctionBlock)
        .map(|p| p.name.clone())
        .collect();
    // case-insensitive decl match, mirroring sema's own resolution
    declared = declared.iter().map(|n| n.to_uppercase()).collect();
    let mut missing = std::collections::BTreeSet::new();
    let mut scan = |ty: &Type| {
        let mut stack = vec![ty.clone()];
        while let Some(t) = stack.pop() {
            match t {
                Type::Fb { name } => {
                    if !declared.contains(&name.to_uppercase())
                        && tplc_mir::layout::builtin_fb_layout(&name).is_none()
                    {
                        missing.insert(name);
                    }
                }
                Type::Array { elem, .. } => stack.push(*elem),
                Type::Ref { to } => stack.push(*to),
                Type::Struct { fields, .. } => {
                    for (_, f) in fields {
                        stack.push(f);
                    }
                }
                _ => {}
            }
        }
    };
    for pou in &module.pous {
        for v in &pou.iface {
            if v.kind == VarKind::InOut {
                continue; // pointer slot — the FB layout itself is never embedded
            }
            scan(&v.ty);
        }
    }
    for gvl in &module.gvls {
        for v in &gvl.vars {
            scan(&v.ty);
        }
    }
    missing.into_iter().collect()
}

fn monolith_cache_root(cli_cache_dir: Option<&PathBuf>, no_cache: bool) -> Option<PathBuf> {
    if no_cache || std::env::var_os("TPLC_NO_COMPILE_CACHE").is_some() {
        return None;
    }
    if let Some(p) = std::env::var_os("TPLC_MONOLITH_CACHE_DIR") {
        return Some(PathBuf::from(p));
    }
    if let Some(p) = cli_cache_dir {
        return Some(p.join("monolith"));
    }
    if let Some(p) = std::env::var_os("TPLC_COMPILE_CACHE_DIR") {
        return Some(PathBuf::from(p).join("monolith"));
    }
    std::env::var_os("HOME")
        .map(PathBuf::from)
        .map(|h| h.join(".cache").join("tplc").join("monolith"))
}

fn assemble_embedded_package(tmp: &std::path::Path, pkg: &[u8]) -> Result<PathBuf, String> {
    let pkg_path = tmp.join("embedded.tplc");
    std::fs::write(&pkg_path, pkg).map_err(|e| format!("write embedded package: {e}"))?;
    let text_path = pkg_path.display().to_string();
    if text_path.contains('\\') || text_path.contains('"') {
        return Err("embedded package path is not assembler-safe".into());
    }
    let asm_path = tmp.join("embedded_package.s");
    let asm = format!(
        ".section .rodata.tplc.pkg,\"a\"\n\
         .balign 16\n\
         .globl tplc_embedded_pkg_start\n\
         .hidden tplc_embedded_pkg_start\n\
         tplc_embedded_pkg_start:\n\
         .incbin \"{text_path}\"\n\
         .globl tplc_embedded_pkg_end\n\
         .hidden tplc_embedded_pkg_end\n\
         tplc_embedded_pkg_end:\n"
    );
    std::fs::write(&asm_path, asm).map_err(|e| format!("write embedded package asm: {e}"))?;
    let obj = tmp.join("embedded_package.o");
    let out = std::process::Command::new("cc")
        .arg("-c")
        .arg(&asm_path)
        .arg("-o")
        .arg(&obj)
        .output()
        .map_err(|e| format!("assemble embedded package: {e}"))?;
    if !out.status.success() {
        return Err(format!(
            "assemble embedded package failed: {}",
            String::from_utf8_lossy(&out.stderr)
        ));
    }
    Ok(obj)
}

fn link_monolith_executable(
    core: &crate::runtime_core::RuntimeCore,
    out_path: &std::path::Path,
    program_obj: &std::path::Path,
    library_objs: &[PathBuf],
    rt_lib: &std::path::Path,
    embedded_pkg_obj: &std::path::Path,
    strip: bool,
) -> Result<(), String> {
    let mut cmd = std::process::Command::new(&core.linker);
    if strip {
        /* production artifacts ship stripped: the symtab is ~half the
        bytes (15.3 -> 7.4 MB on the trivial program) and the
        runtime-core ships without debug info anyway, so the table
        buys little beyond function names in a backtrace.
        --monolith-unstripped keeps them for fault analysis. */
        cmd.arg("-s");
    }
    cmd.arg("-o")
        .arg(out_path)
        .arg(program_obj)
        .args(library_objs)
        .arg(rt_lib)
        .arg(embedded_pkg_obj)
        .args(&core.args);
    let out = cmd
        .output()
        .map_err(|e| format!("spawn monolith linker: {e}"))?;
    if !out.status.success() {
        return Err(format!(
            "monolith link failed: {}",
            String::from_utf8_lossy(&out.stderr)
        ));
    }
    Ok(())
}

pub(crate) fn cmd_build(args: &[String]) -> ExitCode {
    let mut timings = Timings::new();
    let mut time_mode = false;
    let mut out_path = PathBuf::from("out.tplc");
    let mut change_against: Option<PathBuf> = None;
    let mut target: Option<String> = None;
    let mut allow_retain_loss = false;
    let mut json_mode = false;
    let mut task_period_ns: u64 = 10_000_000;
    let mut prog_version = String::from("0");
    let mut checked_arith = false;
    let mut pic_blob = false;
    let mut library_mode = false;
    let mut monolith = false;
    let mut monolith_unstripped = false;
    let mut deploy_map_arg: Option<String> = None;
    let mut source_bundle_arg: Option<String> = None;
    let mut runtime_core_arg: Option<String> = None;
    let mut package_out: Option<PathBuf> = None;
    let mut cache_dir: Option<PathBuf> = None;
    let mut no_cache = false;
    let mut lib_name: Option<String> = None;
    let mut lib_pkgs: Vec<String> = Vec::new();
    let mut libdirs: Vec<String> = Vec::new();
    let mut renames: Vec<(String, String)> = Vec::new();
    let mut files: Vec<String> = Vec::new();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "-o" => {
                out_path = PathBuf::from(&args[i + 1]);
                i += 1;
            }
            "--change-against" => {
                change_against = Some(PathBuf::from(&args[i + 1]));
                i += 1;
            }
            "--target" => {
                target = Some(args[i + 1].clone());
                i += 1;
            }
            "--allow-retain-loss" => allow_retain_loss = true,
            "--prog-version" => {
                prog_version = args[i + 1].clone();
                i += 1;
            }
            "--json" => json_mode = true,
            "--time" => time_mode = true,
            "--task-period-ns" => {
                task_period_ns = args[i + 1].parse().unwrap_or_else(|_| {
                    eprintln!("tplcc build: bad --task-period-ns value");
                    std::process::exit(2);
                });
                i += 1;
            }
            "--rename" => {
                if let Some((o, n)) = args[i + 1].split_once('=') {
                    renames.push((o.into(), n.into()));
                }
                i += 1;
            }
            "--checked-arith" => checked_arith = true,
            "--pic-blob" => pic_blob = true,
            "--library" => library_mode = true,
            "--monolith" => monolith = true,
            "--monolith-unstripped" => monolith_unstripped = true,
            "--deploy-map" => {
                deploy_map_arg = Some(args[i + 1].clone());
                i += 1;
            }
            "--source-bundle" => {
                source_bundle_arg = Some(args[i + 1].clone());
                i += 1;
            }
            "--emit" => {
                match args[i + 1].as_str() {
                    "package" => monolith = false,
                    "monolith" => monolith = true,
                    other => {
                        eprintln!(
                            "tplcc build: unsupported --emit {other} (want package|monolith)"
                        );
                        return ExitCode::from(2);
                    }
                }
                i += 1;
            }
            "--runtime-core" => {
                runtime_core_arg = Some(args[i + 1].clone());
                i += 1;
            }
            "--package-out" => {
                package_out = Some(PathBuf::from(&args[i + 1]));
                i += 1;
            }
            "--cache-dir" => {
                cache_dir = Some(PathBuf::from(&args[i + 1]));
                i += 1;
            }
            "--no-cache" => no_cache = true,
            "--name" => {
                lib_name = Some(args[i + 1].clone());
                i += 1;
            }
            "--lib" => {
                lib_pkgs.push(args[i + 1].clone());
                i += 1;
            }
            "--libdir" => {
                libdirs.push(args[i + 1].clone());
                i += 1;
            }
            f => files.push(f.into()),
        }
        i += 1;
    }
    if files.is_empty() && lib_pkgs.is_empty() {
        eprintln!("tplcc build: no sources");
        return ExitCode::from(2);
    }
    if monolith && library_mode {
        eprintln!("tplcc build: --monolith cannot be combined with --library");
        return ExitCode::from(2);
    }
    // The package compile cache cannot represent the runtime-core/linker
    // identity yet. Keep monolith builds correct by bypassing it; the
    // monolith artifact cache below keys the final executable correctly.
    let compile_cache_dir =
        if no_cache || monolith || std::env::var_os("TPLC_NO_COMPILE_CACHE").is_some() {
            None
        } else {
            cache_dir
                .clone()
                .or_else(|| std::env::var_os("TPLC_COMPILE_CACHE_DIR").map(PathBuf::from))
        };
    let host = host_triple();
    let eff_triple = target.clone().unwrap_or_else(|| host.clone());
    if monolith && eff_triple != host {
        eprintln!("tplcc build: --monolith currently supports host-native executables only");
        return ExitCode::from(2);
    }
    let runtime_core = if monolith {
        match crate::runtime_core::load(runtime_core_arg.as_deref()) {
            Ok((core, _path)) => Some(core),
            Err(e) => {
                eprintln!("tplcc build: {e}");
                return ExitCode::from(2);
            }
        }
    } else {
        None
    };
    let mut srcs = timings.time("read_srcs", || read_srcs(&files));
    /* --libdir DIR: auto-resolve undeclared library-prefixed
    references from the libdir index — .st files merge, .tplc packages
    join lib_pkgs. The system determines what the project uses; the
    user never "attaches" a library. */
    if !libdirs.is_empty() {
        let t_libs = std::time::Instant::now();
        let rep = libs::resolve(&libdirs, &mut srcs, &mut lib_pkgs);
        if let Some(cache) = &compile_cache_dir {
            let rewrites = crate::libpkg_cache::rewrite_pulled_sources(
                &rep.pulled,
                &mut srcs,
                &mut lib_pkgs,
                &libdirs,
                cache,
                &eff_triple,
                target.as_deref(),
                checked_arith,
            );
            for r in rewrites {
                eprintln!("tplcc: libpkg: {r}");
            }
        }
        timings.record("libs_resolve", t_libs);
        for p in &rep.pulled {
            eprintln!("tplcc: lib: pulled {p}");
        }
    }
    /* --lib <pkg.tplc>: pull the package's ST_SOURCES section into the
    compilation — needed for sema/layout either way (source text is the
    header; bitcode is the body). kind="library" packages whose
    bitcode was built for THIS target additionally take the
    precompiled-link path: their POU bodies link from IrBitcode and
    unreferenced ones are dropped by globaldce. */
    let mut precompiled_libs: Vec<PrecompiledLib> = Vec::new();
    let mut extern_pous: std::collections::HashSet<String> = std::collections::HashSet::new();
    let t_lib_ingest = std::time::Instant::now();
    for lp in &lib_pkgs {
        let mut ls = lib_sources(lp);
        if let Some(meta) = libs::pkg_meta(std::path::Path::new(lp)) {
            if meta.kind == "library" {
                if meta.triple == eff_triple {
                    if let Some(bc) = libs::pkg_bitcode(std::path::Path::new(lp)) {
                        extern_pous.extend(meta.pous.iter().cloned());
                        /* Native hosted builds can link the library's
                        relocatable object directly. Foreign targets keep
                        the bitcode path: their package object is a raw
                        monolithic object and there is no target link step
                        here to merge additional ET_REL inputs. TPLB blobs
                        are likewise not direct linker inputs. */
                        let object = if eff_triple == host {
                            libs::pkg_target_obj(std::path::Path::new(lp)).filter(|obj| {
                                obj.len() > 6
                                    && obj[..4] == [0x7f, b'E', b'L', b'F']
                                    && obj[5] == 1
                                    && (obj[4] == 1 || obj[4] == 2)
                            })
                        } else {
                            None
                        };
                        precompiled_libs.push(PrecompiledLib {
                            path: lp.clone(),
                            bitcode: bc,
                            object,
                        });
                    }
                } else if !meta.triple.is_empty() {
                    eprintln!(
                        "tplcc: warning: {lp} is a library built for {} — falling back to source inclusion (rebuild for {eff_triple} to link precompiled)",
                        meta.triple
                    );
                }
            }
        }
        ls.extend(std::mem::take(&mut srcs));
        srcs = ls;
    }
    /* Object-level linking is all-or-nothing for the precompiled set in
    this first implementation: mixing direct objects with bitcode-linked
    libraries would require two different definitions of overlapping POU
    symbols in one link. Host builds normally have objects for every
    package; any missing/non-ELF object selects the established bitcode
    path for the whole set instead. */
    let use_lib_objects = !precompiled_libs.is_empty()
        && eff_triple == host
        && precompiled_libs.iter().all(|l| l.object.is_some());
    if !lib_pkgs.is_empty() {
        timings.record("lib_package_ingest", t_lib_ingest);
    }
    let (mut out, eff) = timings.time("frontend", || compile_srcs(&srcs));
    let srcs = eff;
    let mut diags = std::mem::take(&mut out.diags);
    if !diags.iter().any(|d| d.severity == tplc_st::Severity::Error) {
        timings.time("sema", || {
            diags.extend(tplc_st::sema::check(&mut out.module));
        });
    }
    let errs = diags
        .iter()
        .filter(|d| d.severity == tplc_st::Severity::Error)
        .count();
    if !json_mode {
        print_diags(&diags, &srcs);
    }
    if errs > 0 {
        if json_mode {
            println!("{}", diag_report(&diags, &srcs, errs, None));
        }
        eprintln!("{errs} error(s)");
        return ExitCode::FAILURE;
    }
    /* layout has no recovery path for genuinely unknown FB member
    types — it sizes structs by map lookup. Validate resolvability
    up front and report through the diagnostic machinery, so a
    missing library is a compile error instead of a compiler panic. */
    if errs == 0 {
        let missing = unresolved_fb_types(&out.module);
        for name in &missing {
            diags.push(tplc_st::Diag::error(
                "TPLC_E_ST_TYPE",
                format!(
                    "unknown FB type {name} — is its library missing?                      (--libdir autoresolves FB_*/*F_* library blocks)"
                ),
                tplc_mir::ir::Prov::None,
            ));
        }
        if !missing.is_empty() {
            let errs2 = diags
                .iter()
                .filter(|d| d.severity == tplc_st::Severity::Error)
                .count();
            if !json_mode {
                print_diags(&diags, &srcs);
            }
            if json_mode {
                println!("{}", diag_report(&diags, &srcs, errs2, None));
            }
            eprintln!("{errs2} error(s)");
            return ExitCode::FAILURE;
        }
    }
    if checked_arith {
        out.module.checked_arith = true;
    }

    let mut cache_key: Option<(PathBuf, String)> = None;
    let mut monolith_cache_key: Option<(PathBuf, String)> = None;
    let t_cache = std::time::Instant::now();
    let key_inputs = crate::compile_cache::KeyInputs {
        sources: &srcs,
        lib_pkgs: &lib_pkgs,
        libdirs: &libdirs,
        target: &eff_triple,
        task_period_ns,
        prog_version: &prog_version,
        checked_arith,
        pic_blob,
        library_mode,
        lib_name: lib_name.as_deref(),
        renames: &renames,
        change_against: change_against.as_deref(),
        deploy_map: deploy_map_arg.as_deref().map(std::path::Path::new),
        source_bundle: source_bundle_arg.as_deref().map(std::path::Path::new),
        allow_retain_loss,
    };
    match crate::compile_cache::fingerprint(&key_inputs) {
        Ok(base_key) => {
            if let Some(dir) = &compile_cache_dir {
                match crate::compile_cache::lookup(dir, &base_key, &out_path) {
                    Ok(true) => {
                        timings.record("compile_cache_lookup", t_cache);
                        if json_mode {
                            let mut report = diag_report(&diags, &srcs, 0, Some(&out_path));
                            report["cache_hit"] = serde_json::json!(true);
                            if time_mode {
                                timings.attach_json(&mut report);
                            }
                            println!("{}", report);
                        } else {
                            if library_mode {
                                println!("wrote {} (library)", out_path.display());
                            } else {
                                println!("wrote {}", out_path.display());
                            }
                            if time_mode {
                                timings.print_human("build (cache hit)");
                            }
                        }
                        return ExitCode::SUCCESS;
                    }
                    Ok(false) => cache_key = Some((dir.clone(), base_key.clone())),
                    Err(e) => eprintln!("tplcc: warning: compile cache lookup: {e}"),
                }
            }
            if monolith {
                if let (Some(root), Some(core)) = (
                    monolith_cache_root(cache_dir.as_ref(), no_cache),
                    runtime_core.as_ref(),
                ) {
                    let key = crate::monolith_cache::key(&base_key, &core.fingerprint());
                    match crate::monolith_cache::lookup(
                        &root,
                        &key,
                        &out_path,
                        package_out.as_deref(),
                    ) {
                        Ok(true) => {
                            timings.record("monolith_cache_lookup", t_cache);
                            if json_mode {
                                let mut report = diag_report(&diags, &srcs, 0, Some(&out_path));
                                report["cache_hit"] = serde_json::json!(true);
                                report["monolith"] = serde_json::json!(true);
                                if time_mode {
                                    timings.attach_json(&mut report);
                                }
                                println!("{}", report);
                            } else {
                                println!("wrote {}", out_path.display());
                                if time_mode {
                                    timings.print_human("build (monolith cache hit)");
                                }
                            }
                            return ExitCode::SUCCESS;
                        }
                        Ok(false) => monolith_cache_key = Some((root, key)),
                        Err(e) => {
                            eprintln!("tplcc: warning: monolith cache lookup: {e}")
                        }
                    }
                }
            }
        }
        Err(e) => eprintln!("tplcc: warning: compile cache key: {e}"),
    }
    timings.record("compile_cache_lookup", t_cache);

    if library_mode {
        return build_library_pkg(
            &out_path,
            &srcs,
            &diags,
            out.module,
            out.io_bindings,
            target,
            pic_blob,
            checked_arith,
            lib_name,
            &prog_version,
            json_mode,
            time_mode,
            &mut timings,
            cache_key.as_ref(),
        );
    }

    let progs: Vec<&Pou> = out
        .module
        .pous
        .iter()
        .filter(|p| p.kind == PouKind::Program)
        .collect();
    if progs.is_empty() {
        eprintln!("tplcc build: no PROGRAM found");
        return ExitCode::FAILURE;
    }
    for t in &out.module.tasks {
        for pn in &t.programs {
            if !progs.iter().any(|p| p.name.eq_ignore_ascii_case(pn)) {
                eprintln!("tplcc build: task {} binds unknown program {pn}", t.name);
                return ExitCode::FAILURE;
            }
        }
    }
    let program: Pou = progs[0].clone();
    let prog_name = program.name.clone();

    let t_layout = std::time::Instant::now();
    // multi-program image: every PROGRAM pou shares one state blob,
    // field names qualified PROGRAM.var when more than one exists
    let mut layout = tplc_mir::layout::layout_module(&out.module);
    // io triples for descriptor channels
    let io_triples: Vec<(String, tplc_mir::ir::At, u64)> = out
        .io_bindings
        .iter()
        .map(|b| (b.name.clone(), b.at.clone(), b.at.byte))
        .collect();
    let prov_of = |name: &str| -> Option<Prov> {
        let short = name.rsplit('/').next().unwrap_or(name);
        let short = short.rsplit('.').next().unwrap_or(short);
        progs
            .iter()
            .flat_map(|p| p.iface.iter())
            .find(|v| v.name == short)
            .map(|v| v.prov.clone())
            .or_else(|| {
                let (g, n) = name.split_once('.')?;
                out.module
                    .gvls
                    .iter()
                    .find(|gvl| gvl.name == g)
                    .and_then(|gvl| gvl.vars.iter().find(|v| v.name == n))
                    .map(|v| v.prov.clone())
            })
    };
    let descs = desc::emit(&mut layout, &program, &io_triples, &prov_of);
    let layout_hash: [u8; 32] = Sha256::digest(&descs.payload_for_hash).into();
    timings.record("layout_desc", t_layout);

    // online-change analysis (doc 08 §4): diff the predecessor's
    // layout against the new one — denies are compile errors, the
    // approved rule table becomes migrate_desc + tplc_migrate
    let mut migd: Option<tplc_pkg::sections::Migd> = None;
    let mut mig_emit: Option<tplc_mir::migrate::MigrateEmit> = None;
    let t_migrate = std::time::Instant::now();
    if let Some(prev_path) = &change_against {
        use tplc_mir::migrate as mig;
        let prev_bytes =
            std::fs::read(prev_path).unwrap_or_else(|e| panic!("{}: {e}", prev_path.display()));
        let prev = tplc_pkg::reader::Package::parse(&prev_bytes)
            .unwrap_or_else(|e| panic!("prev pkg: {e}"));
        let sec = |t| {
            prev.section(t)
                .unwrap_or_else(|| panic!("prev pkg missing section"))
                .data
        };
        let old_layd =
            tplc_pkg::sections::Layd::decode(sec(tplc_pkg::format::SectionType::LayoutDesc))
                .expect("prev LAYD");
        let old_smap =
            mig::decode_smap(sec(tplc_pkg::format::SectionType::Symmap)).expect("prev SMAP");
        let old_typc =
            mig::decode_typc(sec(tplc_pkg::format::SectionType::TypeCatalog)).expect("prev TYPC");
        let new_smap = mig::decode_smap(&descs.symmap).expect("SMAP");
        let new_typc = mig::decode_typc(&descs.typecat).expect("TYPC");
        let retain_region = |l: &tplc_pkg::sections::Layd| {
            l.regions
                .iter()
                .find(|r| r.kind == 3)
                .map(|r| (r.offset, r.size))
                .unwrap_or((0, 0))
        };
        let old_side = mig::Side {
            leaves: mig::leaf_fields(&old_layd, &old_smap, &old_typc),
            retain_region: retain_region(&old_layd),
        };
        let new_side = mig::Side {
            leaves: mig::leaf_fields(&descs.layd, &new_smap, &new_typc),
            retain_region: retain_region(&descs.layd),
        };
        let plan = mig::diff(&old_side, &new_side, &renames, allow_retain_loss);
        // report every rule; denies are compile errors
        let mut deny_errs = 0;
        let mut ref_resets = 0usize;
        for r in &plan.rules {
            match r {
                mig::Rule::Deny { reason, detail, .. } => {
                    deny_errs += 1;
                    eprintln!("error[CHANGE-DENY{reason}]: {detail}");
                }
                mig::Rule::Dropped {
                    name,
                    retain,
                    ref_reset,
                    ..
                } => {
                    if *ref_reset {
                        ref_resets += 1;
                        eprintln!(
                            "warning: online change: reference field {name} will be reset to null — the referenced layout moved"
                        );
                    } else {
                        eprintln!(
                            "note: field {name} dropped{}",
                            if *retain { " (retain value lost)" } else { "" }
                        )
                    }
                }
                mig::Rule::Alias {
                    old_name, new_name, ..
                } => {
                    eprintln!("note: alias {old_name} → {new_name}")
                }
                _ => {}
            }
        }
        for (name, _) in &plan.refs_preserved {
            eprintln!(
                "note: online change: reference field {name} preserved \
                 (referenced layout unchanged)"
            );
        }
        if ref_resets > 0 {
            eprintln!(
                "warning: online change resets {ref_resets} reference \
                 field(s) to null — re-arm them in the program after \
                 the swap"
            );
        }
        if plan.deny || deny_errs > 0 {
            if json_mode {
                println!("{}", stage_failure_json("change", "online change denied"));
            }
            eprintln!(
                "online change denied: {deny_errs} rule(s) — deploy a                  cold package instead"
            );
            return ExitCode::FAILURE;
        }
        let mut emit = mig::plan_to_emit(&plan);
        emit.predecessor_hash = Sha256::digest(
            sec(tplc_pkg::format::SectionType::LayoutDesc)
                .iter()
                .chain(sec(tplc_pkg::format::SectionType::Symmap).iter())
                .chain(sec(tplc_pkg::format::SectionType::TypeCatalog).iter())
                .copied()
                .collect::<Vec<u8>>(),
        )
        .into();
        // rule table for migrate_desc — field indices as emitted
        let preserved_refs: std::collections::HashSet<u32> =
            plan.refs_preserved.iter().map(|(_, i)| *i).collect();
        let rules = plan
            .rules
            .iter()
            .map(|r| match r {
                mig::Rule::Copy {
                    old_field,
                    new_field,
                    ..
                } => tplc_pkg::sections::MigdRule {
                    kind: 0,
                    severity: 0,
                    transform_id: 0,
                    old_field: *old_field,
                    new_field: *new_field,
                    /* bit2: this copy carries a reference that the
                    runtime may keep (layout unchanged) */
                    aux: if preserved_refs.contains(new_field) {
                        4
                    } else {
                        0
                    },
                },
                mig::Rule::Transform {
                    id,
                    old_field,
                    new_field,
                    ..
                } => tplc_pkg::sections::MigdRule {
                    kind: 1,
                    severity: if matches!(
                        id,
                        mig::Transform::StringTrunc | mig::Transform::ArrayGrow
                    ) {
                        1
                    } else {
                        0
                    },
                    transform_id: *id as u16,
                    old_field: *old_field,
                    new_field: *new_field,
                    aux: 0,
                },
                mig::Rule::DefaultInit { new_field, .. } => tplc_pkg::sections::MigdRule {
                    kind: 2,
                    severity: 0,
                    transform_id: 0,
                    old_field: u32::MAX,
                    new_field: *new_field,
                    aux: 0,
                },
                mig::Rule::Dropped {
                    old_field,
                    retain,
                    ref_reset,
                    ..
                } => tplc_pkg::sections::MigdRule {
                    kind: 3,
                    severity: 1,
                    transform_id: 0,
                    old_field: *old_field,
                    new_field: u32::MAX,
                    /* bit0 retain-lost, bit1 reference reset */
                    aux: (*retain as u32) | ((*ref_reset as u32) << 1),
                },
                mig::Rule::Alias {
                    old_field,
                    new_field,
                    ..
                } => tplc_pkg::sections::MigdRule {
                    kind: 5,
                    severity: 0,
                    transform_id: 0,
                    old_field: *old_field,
                    new_field: *new_field,
                    aux: 0,
                },
                mig::Rule::Deny { reason, field, .. } => tplc_pkg::sections::MigdRule {
                    kind: 4,
                    severity: 2,
                    transform_id: 0,
                    old_field: *field,
                    new_field: u32::MAX,
                    aux: *reason,
                },
            })
            .collect();
        migd = Some(tplc_pkg::sections::Migd {
            predecessor_layout_hash: emit.predecessor_hash,
            predecessor_version: b"prev".to_vec(),
            rules,
            predecessor_layd: old_layd,
        });
        mig_emit = Some(emit);
    }
    if change_against.is_some() {
        timings.record("migrate", t_migrate);
    }

    // uuid from source hash → deterministic per program content
    let mut h = Sha256::new();
    for (_, s) in &srcs {
        h.update(s.as_bytes());
    }
    let sh = h.finalize();
    let mut uuid = [0u8; 16];
    uuid.copy_from_slice(&sh[..16]);

    let io_binds: &'static [IoBind] = Box::leak(out.io_bindings.clone().into_boxed_slice());
    let module_ref: &'static _ = Box::leak(Box::new(out.module));
    let layout_ref: &'static _ = Box::leak(Box::new(layout));
    let prog_ref: &'static Pou = Box::leak(Box::new(program));

    /* --target selects the backend triple; resolved before emission
    so the ABI context offsets match the target's data layout.
    The package's target_obj is a monolithic object for non-host
    targets (the .so link is native-only) */
    let triple = eff_triple.clone();
    if pic_blob && triple == host_triple() {
        eprintln!("tplcc: --pic-blob requires a foreign --target (host builds link a .so)");
        return ExitCode::FAILURE;
    }

    let lctx = Context::create();
    let t_llvm_emit = std::time::Instant::now();
    let llmod = match emit_program_for_target(
        &lctx,
        module_ref,
        layout_ref,
        prog_ref,
        io_binds,
        &prog_name,
        uuid,
        layout_hash,
        mig_emit.as_ref(),
        task_period_ns,
        &triple,
        &extern_pous,
    ) {
        Ok(m) => m,
        Err(e) => {
            eprintln!("tplcc: bad target triple {triple}: {e}");
            return ExitCode::FAILURE;
        }
    };
    timings.record("llvm_emit", t_llvm_emit);
    let t_verify = std::time::Instant::now();
    if let Err(e) = llmod.verify() {
        if json_mode {
            println!("{}", stage_failure_json("verify", e.to_string().as_str()));
        }
        eprintln!("tplcc: LLVM verify failed: {e}");
        return ExitCode::FAILURE;
    }

    if let Err(e) = set_target(&llmod, &triple) {
        eprintln!("tplcc: bad target triple {triple}: {e}");
        return ExitCode::FAILURE;
    }
    timings.record("llvm_verify_target", t_verify);

    /* Precompiled libraries have two distinct artifact roles:
    - native object link: extract their relocatable objects and link
      those directly with the application object (no backend recompile)
    - retained package bitcode: link their IrBitcode into a complete
      module for simulation, inspection, migration, and retargeting.
    When object linking is unavailable the legacy whole-module bitcode
    path compiles library bodies into the application object as before. */
    let t_liblink = std::time::Instant::now();
    if !use_lib_objects && !precompiled_libs.is_empty() {
        if let Err(e) = link_library_bitcode(&llmod, &precompiled_libs, &triple) {
            eprintln!("tplcc: {e}");
            return ExitCode::FAILURE;
        }
        timings.record("lib_bitcode_link", t_liblink);
    }
    let tmp = BuildTmp::new();
    let bc = tmp.join("prog.bc");
    let obj = tmp.join("prog.o");
    let bc_bytes = if use_lib_objects {
        timings.time("emit_object", || {
            emit_object(&llmod, &obj, &triple).unwrap()
        });
        let t_pkg_bc = std::time::Instant::now();
        let bcmod = llmod.clone();
        if let Err(e) = link_library_bitcode(&bcmod, &precompiled_libs, &triple) {
            eprintln!("tplcc: package bitcode: {e}");
            return ExitCode::FAILURE;
        }
        timings.record("lib_bitcode_link", t_pkg_bc);
        timings.time("emit_bitcode", || emit_bitcode(&bcmod, &bc).unwrap());
        std::fs::read(&bc).unwrap()
    } else {
        timings.time("emit_bitcode", || emit_bitcode(&llmod, &bc).unwrap());
        timings.time("emit_object", || {
            emit_object(&llmod, &obj, &triple).unwrap()
        });
        std::fs::read(&bc).unwrap()
    };

    /* link .o + tplc-rt → deployable .so (doc 01 §5: shared object) —
    native triple only; a non-host target_obj is the raw object */
    let mut monolith_rt_lib: Option<PathBuf> = None;
    let mut monolith_library_objs: Vec<PathBuf> = Vec::new();
    let obj_bytes = if triple == host_triple() {
        // The rt source is embedded; rustc produces a lean no_std
        // staticlib (~10KB .so, only `tplc_*` exports + abort).
        // TPLC_RT_LIB overrides for prebuilt archives.
        let t_rt = std::time::Instant::now();
        let rt_lib = match std::env::var("TPLC_RT_LIB") {
            Ok(p) => PathBuf::from(p),
            Err(_) => match crate::rt_cache::prepare_rt_archive(&tmp) {
                Ok(p) => p,
                Err(e) => {
                    eprintln!("tplcc: rt build: {e}");
                    return ExitCode::FAILURE;
                }
            },
        };
        timings.record("rt_prepare", t_rt);
        monolith_rt_lib = Some(rt_lib.clone());
        let map = tmp.join("exports.map");
        std::fs::write(
            &map,
            "{ global: tplc_*; local: *; };
",
        )
        .unwrap();
        let lib_link_objs = if use_lib_objects {
            let t_objprep = std::time::Instant::now();
            match prepare_library_objects(&tmp, &llmod, &precompiled_libs) {
                Ok(paths) => {
                    timings.record("lib_object_prepare", t_objprep);
                    paths
                }
                Err(e) => {
                    eprintln!("tplcc: library object prepare: {e}");
                    return ExitCode::FAILURE;
                }
            }
        } else {
            Vec::new()
        };
        monolith_library_objs = lib_link_objs.clone();
        let so = tmp.join("prog.so");
        let t_link = std::time::Instant::now();
        let mut cc_cmd = std::process::Command::new("cc");
        cc_cmd.args(["-shared", "-o"]).arg(&so).arg(&obj);
        for lo in &lib_link_objs {
            cc_cmd.arg(lo);
        }
        cc_cmd
            .arg(&rt_lib)
            .arg(format!("-Wl,--version-script={}", map.display()))
            /* gc unreferenced archive members: rustc 1.99+ core/
            compiler_builtins drag personality + io-error statics
            into .data even for panic=abort leaf uses; they are
            dead weight the hidden-state scan rightfully rejects.
            exported tplc_* entry points are the gc roots, so live
            rt builtins survive transitively. */
            .arg("-Wl,--gc-sections");
        let cc = cc_cmd.output().unwrap();
        timings.record("link", t_link);
        if !cc.status.success() {
            if json_mode {
                println!(
                    "{}",
                    stage_failure_json("link", &String::from_utf8_lossy(&cc.stderr))
                );
            }
            eprintln!(
                "tplcc: link failed: {}",
                String::from_utf8_lossy(&cc.stderr)
            );
            return ExitCode::FAILURE;
        }
        /* rustc 1.99+ compiler_builtins objects carry a weak
        DW.ref.rust_eh_personality data object into .data even with
        panic=abort; the runtime's hidden-state scan rejects any
        .data/.bss symbol. The reference is dead (nothing unwinds),
        so strip it from the fully-linked .so — relocs are resolved
        by now, which is why objcopy can drop it here but not in
        the archive. Failure to strip is non-fatal: older toolchains
        simply have nothing to remove. */
        let stripped = tmp.join("prog.stripped.so");
        let strip = std::process::Command::new("objcopy")
            .arg("--strip-symbol=DW.ref.rust_eh_personality")
            .arg(&so)
            .arg(&stripped)
            .output();
        let final_so = match strip {
            Ok(o) if o.status.success() => stripped,
            _ => so.clone(),
        };
        std::fs::read(&final_so).unwrap()
    } else {
        /* bare-metal/foreign target: target_obj is the raw object,
        not a linked .so — the MCU shim consumes it statically.
        --pic-blob converts the ET_REL to a TPLB loadable image:
        PC-relative relocs resolved at emit time, absolute/import
        refs carried as a runtime fixup table (no target linker) */
        let raw = std::fs::read(&obj).unwrap();
        if pic_blob {
            match tplc_codegen::elf_blob::build_blob(&raw) {
                Ok(b) => b,
                Err(e) => {
                    eprintln!("tplcc: --pic-blob failed: {e}");
                    return ExitCode::FAILURE;
                }
            }
        } else {
            raw
        }
    };

    // retain hash → hex for manifest
    let lh_hex: String = layout_hash.iter().map(|b| format!("{b:02x}")).collect();
    let uuid_str = format!(
        "{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        uuid[0], uuid[1], uuid[2], uuid[3], uuid[4], uuid[5], uuid[6],
        uuid[7], uuid[8], uuid[9], uuid[10], uuid[11], uuid[12], uuid[13],
        uuid[14], uuid[15]
    );
    let io_json: String = out
        .io_bindings
        .iter()
        .map(|b| {
            let r = match b.at.region {
                AtRegion::I => "I",
                AtRegion::Q => "Q",
                AtRegion::M => "M",
            };
            /* canonical AT text — the deploy-map generator re-emits
               these verbatim in `bind` lines */
            let at = format!(
                "%{}{}{}{}",
                r,
                b.at.width,
                b.at.byte,
                b.at.bit.map(|x| format!(".{x}")).unwrap_or_default()
            );
            format!(
                "{{\"name\":\"{}\",\"at\":\"{}\",\"region\":\"{}\",\"byte\":{},\"bit\":{},\"width\":\"{}\",\"size\":{}}}",
                b.name,
                at,
                r,
                b.at.byte,
                b.at.bit.map(|x| x.to_string()).unwrap_or("null".into()),
                b.at.width,
                b.ty.size()
            )
        })
        .collect::<Vec<_>>()
        .join(",");
    // manifest requires: runtime resource needs verified pre-load
    // (same extent formula the descriptor's image_*_bytes uses)
    let img_need = |r: AtRegion| -> u64 {
        io_binds
            .iter()
            .filter(|b| b.at.region == r)
            .map(|b| b.at.byte + b.ty.size().max(1))
            .max()
            .unwrap_or(0)
    };
    let checked_json = if checked_arith {
        ",\"checked_arith\":true"
    } else {
        ""
    };
    let objfmt_json = if pic_blob {
        ",\"target_obj_format\":\"tplb\""
    } else {
        ""
    };
    let manifest = format!(
        "{{\"schema\":\"tplc.manifest.v1\",\"name\":\"{prog_name}\",\"version\":\"{prog_version}\",\"package_uuid\":\"{uuid_str}\",\"abi_version\":1,\"layout_hash\":\"{lh_hex}\",\"target_triple\":\"{triple}\",\"requires\":{{\"image_in_bytes\":{},\"image_out_bytes\":{},\"marker_bytes\":{},\"retain_bytes\":{},\"state_blob_bytes\":{}}}{checked_json}{objfmt_json}}}",
        img_need(AtRegion::I),
        img_need(AtRegion::Q),
        img_need(AtRegion::M),
        layout_ref.retain_size,
        layout_ref.total_size
    );
    let src_bundle: String = srcs
        .iter()
        .map(|(f, s)| format!("==== {f}\n{s}\n"))
        .collect();

    let t_package = std::time::Instant::now();
    let mut w = PackageWriter::new();
    w.uuid_str(&uuid_str).unwrap();
    w.add_section(SectionType::Manifest, manifest.into_bytes(), false, 1, 0)
        .unwrap();
    w.add_section(SectionType::IrBitcode, bc_bytes, true, 1, 0)
        .unwrap();
    w.add_section(SectionType::TargetObj, obj_bytes, true, 1, 0)
        .unwrap(); // aux=0 → targets[0]
    w.add_section(SectionType::Symmap, descs.symmap, true, 1, 0)
        .unwrap();
    w.add_section(SectionType::TypeCatalog, descs.typecat, true, 1, 0)
        .unwrap();
    w.add_section(SectionType::LayoutDesc, descs.layd.encode(), true, 1, 0)
        .unwrap();
    w.add_section(
        SectionType::IoMap,
        format!("[{io_json}]").into_bytes(),
        false,
        1,
        0,
    )
    .unwrap();
    /* --deploy-map FILE: explicit map replaces the generated one.
    PackageWriter appends — there is no type-unique replacement —
    so the generated section must not be emitted at all when an
    override is given, or readers would see whichever the TOC
    iteration hits first.  Same override semantics as
    `pkg add-section`, except it lands in one compile pass and
    therefore also reaches --monolith output (the embedded package
    carries the map the static boot file-pumps / passes to the
    in-process EC master). */
    let deploy_map_text: Option<String> = if let Some(dm_path) = &deploy_map_arg {
        match std::fs::read_to_string(dm_path) {
            Ok(t) => Some(t),
            Err(e) => {
                eprintln!("tplcc build: cannot read --deploy-map {dm_path}: {e}");
                return ExitCode::from(2);
            }
        }
    } else {
        crate::deploymap::generate(&srcs, &out.io_bindings)
    };
    if let Some(deploy_map) = deploy_map_text {
        w.add_section(SectionType::DeployMap, deploy_map.into_bytes(), false, 1, 0)
            .unwrap();
    }
    if let Some(m) = migd {
        w.add_section(SectionType::MigrateDesc, m.encode(), true, 1, 0)
            .unwrap();
    }
    w.add_section(
        SectionType::Toolchain,
        format!(
            "{{\"tplcc\":\"{}\",\"rustc\":\"{}\",\"llvm\":\"{}\",\"host\":\"{}\"}}",
            env!("CARGO_PKG_VERSION"),
            env!("TPLC_RUSTC"),
            env!("TPLC_LLVM"),
            env!("TPLC_HOST"),
        )
        .into_bytes(),
        false,
        1,
        0,
    )
    .unwrap();
    w.add_section(SectionType::StSources, src_bundle.into_bytes(), false, 1, 0)
        .unwrap();
    /* SourceManifest (0x0040): the complete authoring document the
       build came from (FBD JSON, ST sources, HMI screens, curves,
       tunes, alarms, watch exprs). `StSources` is the compile input;
       this is provenance for diff/audit/re-open. */
    if let Some(sb_path) = &source_bundle_arg {
        match std::fs::read(sb_path) {
            Ok(bytes) => {
                w.add_section(SectionType::SourceManifest, bytes, false, 1, 0)
                    .unwrap();
            }
            Err(e) => {
                eprintln!("tplcc build: cannot read --source-bundle {sb_path}: {e}");
                return ExitCode::from(2);
            }
        }
    }
    let pkg = w.build().unwrap();
    if let Some(pp) = &package_out {
        std::fs::write(pp, &pkg).unwrap();
    }
    if monolith {
        let Some(core) = &runtime_core else {
            eprintln!("tplcc: internal error: monolith runtime core not loaded");
            return ExitCode::FAILURE;
        };
        let Some(rt_lib) = &monolith_rt_lib else {
            eprintln!("tplcc: internal error: monolith rt archive unavailable");
            return ExitCode::FAILURE;
        };
        let t_asm = std::time::Instant::now();
        let embedded_obj = match assemble_embedded_package(&tmp, &pkg) {
            Ok(o) => o,
            Err(e) => {
                eprintln!("tplcc: {e}");
                return ExitCode::FAILURE;
            }
        };
        timings.record("monolith_embed", t_asm);
        let t_mono = std::time::Instant::now();
        if let Err(e) = link_monolith_executable(
            core,
            &out_path,
            &obj,
            &monolith_library_objs,
            rt_lib,
            &embedded_obj,
            !monolith_unstripped,
        ) {
            if json_mode {
                println!("{}", stage_failure_json("monolith_link", &e));
            }
            eprintln!("tplcc: {e}");
            return ExitCode::FAILURE;
        }
        timings.record("monolith_link", t_mono);
        if let Some((root, key)) = &monolith_cache_key {
            timings.time("monolith_cache_store", || {
                if let Err(e) = crate::monolith_cache::store(root, key, &out_path, &pkg) {
                    eprintln!("tplcc: warning: monolith cache store: {e}");
                }
            });
        }
    } else {
        std::fs::write(&out_path, &pkg).unwrap();
    }
    timings.record("package_write", t_package);
    if let Some((dir, key)) = &cache_key {
        timings.time("compile_cache_store", || {
            if let Err(e) = crate::compile_cache::store(dir, key, &out_path) {
                eprintln!("tplcc: warning: compile cache store: {e}");
            }
        });
    }
    if json_mode {
        let mut report = diag_report(&diags, &srcs, 0, Some(&out_path));
        if cache_key.is_some() {
            report["cache_hit"] = serde_json::json!(false);
        }
        if use_lib_objects {
            report["library_object_link"] = serde_json::json!(true);
        }
        if monolith {
            report["monolith"] = serde_json::json!(true);
        }
        if time_mode {
            timings.attach_json(&mut report);
        }
        println!("{}", report);
    } else {
        println!("wrote {}", out_path.display());
        if time_mode {
            timings.print_human("build");
        }
    }
    ExitCode::SUCCESS
}

/// `tplcc build --library` — package a FUNCTION/FUNCTION_BLOCK
/// collection with no PROGRAM, GVLs, or tasks. The result is a
/// link-time artifact (`"kind":"library"` in the manifest), not a
/// loadable program image: sections are Manifest, IrBitcode,
/// TargetObj (the relocatable object, or TPLB with --pic-blob),
/// StSources, Toolchain. Consumed today via `--lib` source inclusion;
/// precompiled symbol linking is future work.
#[allow(clippy::too_many_arguments)]
fn build_library_pkg(
    out_path: &PathBuf,
    srcs: &[(String, String)],
    diags: &[tplc_st::Diag],
    module: tplc_mir::ir::Module,
    io_bindings: Vec<IoBind>,
    target: Option<String>,
    pic_blob: bool,
    checked_arith: bool,
    lib_name: Option<String>,
    prog_version: &str,
    json_mode: bool,
    time_mode: bool,
    timings: &mut Timings,
    cache_key: Option<&(PathBuf, String)>,
) -> ExitCode {
    if module.pous.iter().any(|p| p.kind == PouKind::Program) {
        eprintln!("tplcc build --library: PROGRAM found — libraries contain FUNCTION/FUNCTION_BLOCK POUs only");
        return ExitCode::FAILURE;
    }
    if !module.gvls.is_empty() {
        eprintln!(
            "tplcc build --library: VAR_GLOBAL/VAR_EXTERNAL not supported in library packages — consume via --lib source inclusion instead"
        );
        return ExitCode::FAILURE;
    }
    if !module.tasks.is_empty() {
        eprintln!("tplcc build --library: TASK declarations not supported in library packages");
        return ExitCode::FAILURE;
    }
    if !io_bindings.is_empty() && !json_mode {
        eprintln!(
            "warning: --library: {} io binding(s) ignored (no program image)",
            io_bindings.len()
        );
    }

    let t_layout = std::time::Instant::now();
    let fb_types = tplc_mir::layout::library_fb_types(&module);
    let layout: &'static tplc_mir::layout::Layout =
        Box::leak(Box::new(tplc_mir::layout::Layout::library(fb_types)));
    timings.record("layout", t_layout);
    let module_ref: &'static tplc_mir::ir::Module = Box::leak(Box::new(module));

    let triple = target.unwrap_or_else(host_triple);
    if pic_blob && triple == host_triple() {
        eprintln!(
            "tplcc: --pic-blob requires a foreign --target (host builds emit the raw object)"
        );
        return ExitCode::FAILURE;
    }

    let lctx = Context::create();
    let t_llvm_emit = std::time::Instant::now();
    let llmod = match emit_library_for_target(&lctx, module_ref, layout, &triple) {
        Ok(m) => m,
        Err(e) => {
            eprintln!("tplcc: {e}");
            return ExitCode::FAILURE;
        }
    };
    timings.record("llvm_emit", t_llvm_emit);
    let t_verify = std::time::Instant::now();
    if let Err(e) = llmod.verify() {
        if json_mode {
            println!("{}", stage_failure_json("verify", &e.to_string()));
        }
        eprintln!("tplcc: LLVM verify failed: {e}");
        return ExitCode::FAILURE;
    }
    if let Err(e) = set_target(&llmod, &triple) {
        eprintln!("tplcc: bad target triple {triple}: {e}");
        return ExitCode::FAILURE;
    }
    timings.record("llvm_verify_target", t_verify);
    let tmp = BuildTmp::new();
    let bc = tmp.join("lib.bc");
    let obj = tmp.join("lib.o");
    timings.time("emit_bitcode", || emit_bitcode(&llmod, &bc).unwrap());
    timings.time("emit_object", || {
        emit_object(&llmod, &obj, &triple).unwrap()
    });
    let bc_bytes = std::fs::read(&bc).unwrap();

    /* library target_obj is always the relocatable object: POU symbols
    stay linkable for a future precompiled-consumption path, and no
    program entry points exist to justify a .so link */
    let raw = std::fs::read(&obj).unwrap();
    let obj_bytes = if pic_blob {
        match tplc_codegen::elf_blob::build_blob(&raw) {
            Ok(b) => b,
            Err(e) => {
                eprintln!("tplcc: --pic-blob failed: {e}");
                return ExitCode::FAILURE;
            }
        }
    } else {
        raw
    };

    let mut h = Sha256::new();
    for (_, s) in srcs {
        h.update(s.as_bytes());
    }
    let sh = h.finalize();
    let mut uuid = [0u8; 16];
    uuid.copy_from_slice(&sh[..16]);
    let uuid_str = format!(
        "{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        uuid[0], uuid[1], uuid[2], uuid[3], uuid[4], uuid[5], uuid[6],
        uuid[7], uuid[8], uuid[9], uuid[10], uuid[11], uuid[12], uuid[13],
        uuid[14], uuid[15]
    );
    let name = lib_name.unwrap_or_else(|| {
        out_path
            .file_stem()
            .map(|s| s.to_string_lossy().into_owned())
            .unwrap_or_else(|| "library".into())
    });
    let checked_json = if checked_arith {
        ",\"checked_arith\":true"
    } else {
        ""
    };
    let objfmt_json = if pic_blob {
        ",\"target_obj_format\":\"tplb\""
    } else {
        ""
    };
    let pous_json = format!(
        ",\"pous\":[{}]",
        module_ref
            .pous
            .iter()
            .map(|p| format!("\"{}\"", p.name.to_uppercase()))
            .collect::<Vec<_>>()
            .join(",")
    );
    let manifest = format!(
        "{{\"schema\":\"tplc.manifest.v1\",\"name\":\"{name}\",\"version\":\"{prog_version}\",\"package_uuid\":\"{uuid_str}\",\"abi_version\":1,\"kind\":\"library\",\"target_triple\":\"{triple}\"{checked_json}{objfmt_json}{pous_json}}}"
    );
    let src_bundle: String = srcs
        .iter()
        .map(|(f, s)| format!("==== {f}\n{s}\n"))
        .collect();

    let t_package = std::time::Instant::now();
    let mut w = PackageWriter::new();
    w.uuid_str(&uuid_str).unwrap();
    w.add_section(SectionType::Manifest, manifest.into_bytes(), false, 1, 0)
        .unwrap();
    w.add_section(SectionType::IrBitcode, bc_bytes, true, 1, 0)
        .unwrap();
    w.add_section(SectionType::TargetObj, obj_bytes, true, 1, 0)
        .unwrap();
    w.add_section(SectionType::StSources, src_bundle.into_bytes(), false, 1, 0)
        .unwrap();
    w.add_section(
        SectionType::Toolchain,
        format!(
            "{{\"tplcc\":\"{}\",\"rustc\":\"{}\",\"llvm\":\"{}\",\"host\":\"{}\"}}",
            env!("CARGO_PKG_VERSION"),
            env!("TPLC_RUSTC"),
            env!("TPLC_LLVM"),
            env!("TPLC_HOST"),
        )
        .into_bytes(),
        false,
        1,
        0,
    )
    .unwrap();
    let pkg = w.build().unwrap();
    std::fs::write(out_path, pkg).unwrap();
    timings.record("package_write", t_package);
    if let Some((dir, key)) = cache_key {
        timings.time("compile_cache_store", || {
            if let Err(e) = crate::compile_cache::store(dir, key, out_path) {
                eprintln!("tplcc: warning: compile cache store: {e}");
            }
        });
    }
    if json_mode {
        let mut report = diag_report(diags, srcs, 0, Some(out_path));
        if cache_key.is_some() {
            report["cache_hit"] = serde_json::json!(false);
        }
        if time_mode {
            timings.attach_json(&mut report);
        }
        println!("{}", report);
    } else {
        println!("wrote {} (library)", out_path.display());
        if time_mode {
            timings.print_human("library build");
        }
    }
    ExitCode::SUCCESS
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn library_bitcode_link_uses_exact_buffer() {
        let ctx = Context::create();
        let libm = ctx.create_module("tplc_lib_mod");
        let void = ctx.void_type();
        let fty = void.fn_type(&[], false);
        let f = libm.add_function("tplc_test_lib_fn", fty, Some(Linkage::External));
        let entry = ctx.append_basic_block(f, "entry");
        let builder = ctx.create_builder();
        builder.position_at_end(entry);
        builder.build_return(None).unwrap();

        let dir = std::env::temp_dir().join(format!("tplcc_linklib_{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let bc_path = dir.join("lib.bc");
        libm.write_bitcode_to_path(&bc_path);
        let bitcode = std::fs::read(&bc_path).unwrap();
        let _ = std::fs::remove_dir_all(&dir);

        let exact = inkwell::memory_buffer::MemoryBuffer::create_from_memory_range_copy(
            bitcode.as_slice(),
            "exact",
        );
        assert!(inkwell::module::Module::parse_bitcode_from_buffer(&exact, &ctx).is_ok());

        let mut with_nul = bitcode.clone();
        with_nul.push(0);
        let corrupted = inkwell::memory_buffer::MemoryBuffer::create_from_memory_range_copy(
            with_nul.as_slice(),
            "corrupted",
        );
        assert!(inkwell::module::Module::parse_bitcode_from_buffer(&corrupted, &ctx).is_err());

        let prog = ctx.create_module("prog");
        let libs = vec![PrecompiledLib {
            path: "lib.tplc".into(),
            bitcode,
            object: None,
        }];
        link_library_bitcode(&prog, &libs, "x86_64-unknown-linux-gnu").unwrap();
        assert!(prog.get_function("tplc_test_lib_fn").is_some());
    }
}
