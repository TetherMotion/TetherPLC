use crate::helpers::*;
use crate::libs;
use std::process::ExitCode;
pub(crate) fn cmd_check(args: &[String]) -> ExitCode {
    let mut timings = Timings::new();
    let mut json_mode = false;
    let mut time_mode = false;
    let mut lib_pkgs: Vec<String> = Vec::new();
    let mut libdirs: Vec<String> = Vec::new();
    let mut files: Vec<String> = Vec::new();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--json" => json_mode = true,
            "--time" => time_mode = true,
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
    let mut srcs = timings.time("read_srcs", || read_srcs(&files));
    if !libdirs.is_empty() {
        timings.time("libs_resolve", || {
            libs::resolve(&libdirs, &mut srcs, &mut lib_pkgs);
        });
    }
    if !lib_pkgs.is_empty() {
        timings.time("lib_sources", || {
            for lp in &lib_pkgs {
                let mut ls = lib_sources(lp);
                ls.extend(std::mem::take(&mut srcs));
                srcs = ls;
            }
        });
    }
    let (mut out, eff) = timings.time("frontend", || compile_srcs(&srcs));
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
    if json_mode {
        let mut report = diag_report(&diags, &eff, errs, None);
        if time_mode {
            timings.attach_json(&mut report);
        }
        println!("{}", report);
    } else {
        print_diags(&diags, &eff);
        if time_mode {
            timings.print_human("check");
        }
    }
    if errs > 0 {
        eprintln!("{errs} error(s)");
        ExitCode::FAILURE
    } else {
        if !json_mode {
            println!("ok: {} pou(s)", out.module.pous.len());
        }
        ExitCode::SUCCESS
    }
}
