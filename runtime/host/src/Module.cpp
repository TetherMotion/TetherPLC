/* Module.cpp — module binding + ABI validation (plan doc 02 §4.1, §9).
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/Module.hpp>
#include <tplc/host/ElfScan.hpp>

#include <dlfcn.h>
#include <cstring>

/* Monolithic executables link the generated program object directly.
   In the legacy tether-plc binary these weak references stay null;
   in a monolith they bind to the embedded program's strong exports. */
extern "C" {
uint32_t tplc_abi_version(void) __attribute__((weak));
const TplcProgramDescriptor* tplc_get_descriptor(void) __attribute__((weak));
int32_t tplc_init(TplcCtx*) __attribute__((weak));
void tplc_shutdown(TplcCtx*) __attribute__((weak));
int32_t tplc_task_run(TplcTaskCtx*) __attribute__((weak));
int32_t tplc_migrate(TplcMigrateCtx*) __attribute__((weak));
const TplcVarDesc* tplc_get_vars(uint32_t*) __attribute__((weak));
const TplcTaskEvent* tplc_get_task_events(uint32_t*) __attribute__((weak));
}

namespace tplc {

Module::~Module() {
    if (handle_) dlclose(handle_);
}
Module::Module(Module&& o) noexcept
    : handle_(o.handle_), embedded_(o.embedded_), sym_(o.sym_), desc_(o.desc_) {
    o.handle_ = nullptr; o.embedded_ = false; o.sym_ = {}; o.desc_ = nullptr;
}
Module& Module::operator=(Module&& o) noexcept {
    if (this != &o) {
        if (handle_) dlclose(handle_);
        handle_ = o.handle_; embedded_ = o.embedded_;
        sym_ = o.sym_; desc_ = o.desc_;
        o.handle_ = nullptr; o.embedded_ = false;
        o.sym_ = {}; o.desc_ = nullptr;
    }
    return *this;
}

static void* req_sym(void* h, const char* name, Status& st) {
    dlerror();
    void* p = dlsym(h, name);
    const char* e = dlerror();
    if (e || !p) {
        st = Status::Err(TPLC_E_HOST_SYM,
                         std::string("missing symbol ") + name);
        return nullptr;
    }
    return p;
}

/* Shared validation for dlopen'ed and statically linked programs.  The
   acquisition mechanism differs; the ABI contract does not. */
Status Module::validateSymbols(Module& m, uint32_t host_caps) {
    /* ABI version gate (doc 02 §1.2: exact match in v1) */
    if (m.sym_.abi_version() != TPLC_ABI_VERSION)
        return Status::Err(TPLC_E_ABI_MISMATCH,
                           "module abi_version " +
                           std::to_string(m.sym_.abi_version()));

    /* descriptor validation */
    const TplcProgramDescriptor* d = m.sym_.get_descriptor();
    if (!d)
        return Status::Err(TPLC_E_HOST_DESC, "null descriptor");
    if (d->struct_size != sizeof(TplcProgramDescriptor))
        return Status::Err(TPLC_E_HOST_DESC, "descriptor size");
    if (d->abi_version != TPLC_ABI_VERSION)
        return Status::Err(TPLC_E_ABI_MISMATCH,
                           "descriptor abi_version");
    if (d->abi_ext & ~host_caps)
        return Status::Err(TPLC_E_ABI_EXT_UNMET,
                           "module requires abi_ext " +
                           std::to_string(d->abi_ext & ~host_caps));
    /* name must be NUL-terminated within the fixed field */
    if (!memchr(d->name, 0, TPLC_PROG_NAME_MAX))
        return Status::Err(TPLC_E_HOST_DESC, "name not terminated");
    if ((d->flags & 1u) && !m.sym_.migrate)
        return Status::Err(TPLC_E_HOST_DESC,
                           "has_migrate flag but no symbol");
    if (d->task_count == 0 || !d->tasks || !d->task_fns ||
        d->task_fn_count == 0)
        return Status::Err(TPLC_E_HOST_DESC, "empty task table");
    for (uint32_t i = 0; i < d->task_count; i++) {
        const TplcTaskDesc& t = d->tasks[i];
        if (t.entry_index >= d->task_fn_count)
            return Status::Err(TPLC_E_HOST_DESC,
                               "task entry_index out of table");
        if (t.kind == TPLC_TASK_CYCLIC && t.period_ns == 0)
            return Status::Err(TPLC_E_HOST_DESC,
                               "cyclic task without period");
        if (t.kind == TPLC_TASK_EVENT) {
            /* EVENT tasks require the trigger table export; the
               scheduler treats a missing entry as manual-only      */
            if (!(d->abi_ext & TPLC_EXT_EVENT_TASKS) ||
                !m.sym_.get_task_events)
                return Status::Err(
                    TPLC_E_ABI_EXT_UNMET,
                    "event task without tplc_get_task_events");
        }
        if (t.kind == TPLC_TASK_RESERVED_SFC)
            return Status::Err(TPLC_E_ABI_EXT_UNMET,
                               "task kind not implemented in v1");
    }
    if (d->io_binding_count && !d->io_bindings)
        return Status::Err(TPLC_E_HOST_DESC, "null io_bindings");
    if (d->retain_size &&
        d->retain_offset + d->retain_size > d->state_blob_size)
        return Status::Err(TPLC_E_HOST_RANGE, "retain range");

    m.desc_ = d;
    return Status::Ok();
}

Result<Module> Module::open(const std::string& path, uint32_t host_caps) {
    /* post-link scanner first (doc 15 §4.3): never dlopen bytes that
       carry kernel-gate opcodes or violate segment/library policy */
    Status sst = scanModuleFile(path);
    if (!sst.ok()) return Result<Module>::Err(sst);

    Module m;
    void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h)
        return Result<Module>::Err(TPLC_E_HOST_DLOPEN, dlerror());
    m.handle_ = h;

    Status st;
    m.sym_.abi_version =
        (decltype(m.sym_.abi_version))req_sym(h, TPLC_SYM_ABI_VERSION, st);
    m.sym_.get_descriptor =
        (decltype(m.sym_.get_descriptor))req_sym(h, TPLC_SYM_DESCRIPTOR, st);
    m.sym_.init =
        (decltype(m.sym_.init))req_sym(h, TPLC_SYM_INIT, st);
    m.sym_.shutdown =
        (decltype(m.sym_.shutdown))req_sym(h, TPLC_SYM_SHUTDOWN, st);
    m.sym_.task_run =
        (decltype(m.sym_.task_run))req_sym(h, TPLC_SYM_TASK_RUN, st);
    if (!st.ok()) return Result<Module>::Err(st);

    dlerror();
    m.sym_.migrate =
        (decltype(m.sym_.migrate))dlsym(h, TPLC_SYM_MIGRATE);
    dlerror(); /* optional — absence is legal */

    dlerror();
    m.sym_.get_vars =
        (decltype(m.sym_.get_vars))dlsym(h, "tplc_get_vars");
    dlerror(); /* optional — library packages have no var table */

    dlerror();
    m.sym_.get_task_events =
        (decltype(m.sym_.get_task_events))dlsym(h, "tplc_get_task_events");
    dlerror(); /* optional — no event tasks in most modules */

    if (Status vst = validateSymbols(m, host_caps); !vst.ok())
        return Result<Module>::Err(vst);
    return Result<Module>::Ok(std::move(m));
}

Result<Module> Module::openStatic(uint32_t host_caps) {
    Module m;
    if (!staticProgramAvailable())
        return Result<Module>::Err(TPLC_E_HOST_SYM,
                                   "no statically linked PLC program");

    m.embedded_ = true;
    m.sym_.abi_version = &tplc_abi_version;
    m.sym_.get_descriptor = &tplc_get_descriptor;
    m.sym_.init = &tplc_init;
    m.sym_.shutdown = &tplc_shutdown;
    m.sym_.task_run = &tplc_task_run;
    m.sym_.migrate = &tplc_migrate;
    m.sym_.get_vars = &tplc_get_vars;
    m.sym_.get_task_events = &tplc_get_task_events;

    if (Status vst = validateSymbols(m, host_caps); !vst.ok())
        return Result<Module>::Err(vst);
    return Result<Module>::Ok(std::move(m));
}

bool Module::staticProgramAvailable() {
    return &tplc_abi_version != nullptr &&
           &tplc_get_descriptor != nullptr &&
           &tplc_init != nullptr &&
           &tplc_shutdown != nullptr &&
           &tplc_task_run != nullptr;
}

} /* namespace tplc */
