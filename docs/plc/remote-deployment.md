# Remote Linux deployment over SSH

`tplc serve` can turn a reachable Linux user account into a managed PLC
target. The WebUI stores only non-secret connection settings; OpenSSH performs
authentication, host-key checking, forwarding, and transport encryption. The
remote runtime remains a normal `tether-plc` ctl endpoint — the browser's
existing binary ctl stream is merely forwarded through SSH — so deploy,
monitoring, debugging, fieldbus status, retain data, and package management use
the same code path as a local runtime.

This page is the as-built contract for the SSH target implementation.

## 1. Architecture

```
browser WebUI
   │ websocket /ws (JSON meta + binary ctl frames)
   ▼
tplc serve on the engineering machine
   │ compile meta-op → local tplcc / runtime-core cache
   │ remote_* meta-op → OpenSSH client (BatchMode)
   ▼
remote Linux user account
   ~/.local/share/tplc-remote/bin/agent.sh
   ~/.local/share/tplc-remote/artifacts/<sha256>.tplx
   ~/.config/systemd/user/tplc-<instance>.service   (when available)
   └── tether-plc monolith, ctl Unix socket under run/

ctl data path:
browser → tplc serve → ssh -L <local-uds>:<remote-uds> → remote ctl
```

There is no second runtime-management protocol. `remote_deploy` manages only
the machine/runtime layer: artifact identity, runtime-core/toolchain updates,
process replacement, supervision, and health. Ordinary logic packages still go
through the existing chunked ctl deploy/prepare/start or online-change ops.
Because those ctl frames are forwarded transparently, the WebUI does not need a
remote-specific program-deploy implementation.

The ctl socket is never exposed on TCP by this feature. SSH forwarding creates a
local Unix socket owned by the `tplc serve` user and forwards it to the remote
runtime's Unix socket.

## 2. Prerequisites and security model

Engineering machine (`tplc serve` host):

- OpenSSH client (`ssh`) and coreutils `timeout`;
- the matching `tplc`/`tplcc` build plus the runtime-core cache;
- key, agent, certificate, or ssh-config based authentication. Password and
  keyboard-interactive authentication are intentionally unsupported because
  serve runs OpenSSH with `BatchMode=yes` and must never prompt or store
  passwords.

Remote host:

- Linux on the **same CPU architecture** as the engineering machine (currently
  enforced from `uname -m`; cross-architecture deployment is not implicit in
  the local runtime-core cache);
- a POSIX shell, `tar`, standard file utilities, and writable `$HOME`;
- `/dev/shm` for the process image;
- optional `systemd --user` for supervision. Without it the agent falls back to
  a detached `nohup` process and the UI reports `nohup` rather than pretending
  crash/reboot recovery exists.

Host-key behavior is explicit:

- default: OpenSSH strict checking; unknown or changed host keys fail;
- `acceptNew`: OpenSSH `StrictHostKeyChecking=accept-new`, a trust-on-first-use
  convenience. It does not override an already known, changed key.

The remote installation is rootless. It does not use sudo, does not install
system packages, does not copy private keys, and does not write outside the
locations below except for the optional user systemd unit. Runtime artifacts
are uploaded mode `755` and content-addressed by SHA-256.

Raw EtherCAT is the main privilege boundary: a rootless user service normally
cannot open raw NIC sockets. UDP-emulated buses and file transports work
rootless. Production raw-fieldbus deployment may still require host-specific
capability, device, or network configuration outside this feature's automatic
scope.

## 3. Remote filesystem and service layout

For instance `<name>` (sanitized to `[A-Za-z0-9_.-]`) the agent uses:

```
~/.local/share/tplc-remote/
  bin/agent.sh                  small POSIX shell control agent
  bin/tplc-image                image creation helper copied from the build
  artifacts/<artifact-sha>.tplx immutable monolithic runtime executables
  lib/<libs-sha>/               immutable content-addressed shared-library closures
  lib/current                   fallback symlink; state/<name>.state selects the
                                artifact-compatible closure for managed launches
  packages/<name>/              deployed .tplc packages and bootgen lineage
  retain/<name>/                retain bytes
  runbook/<name>/               fault/restart runbook state
  sim/<name>/                   file-transport and EtherCAT simdir state
  run/<name>.ctl                runtime ctl Unix socket
  run/<name>.freeze             freeze/resume handoff state
  run/<name>.resume             exact-once successor-resume instruction
  run/<name>.pid                best-effort pid mirror for diagnostics
  run/<name>.log                runtime stdout/stderr
  state/<name>.state            desired/current artifact metadata
```

When `systemctl --user` is available, the agent also writes and enables:

```
~/.config/systemd/user/tplc-<name>.service
```

The unit runs `agent.sh run <name>` in the foreground, with `Restart=always`
and rate limits. `agent.sh run` reads the state file, creates the process
image, consumes a pending resume handoff exactly once, records its pid, and
then `exec`s the runtime so systemd supervises the real process. Intentional
management stops use `systemctl --user stop`, which systemd correctly treats as
an operator stop rather than a crash.

User lingering controls boot behavior. With `linger=yes`, the user manager and
enabled PLC service can start at host boot without an interactive login. With
`linger=no`, service startup normally waits until the user's systemd instance
starts (commonly first login). The WebUI status displays the reported linger
state; enabling lingering is a host-administration decision and is not done
silently by the deployer.

## 4. Version and update determination

`remote_deploy` refreshes the remote probe and compares these local facts with
remote metadata:

- runtime-core fingerprint — the same fingerprint used by `tplcc build
  --monolith`, covering the cached runtime-core inputs/linker contract;
- compiler executable SHA-256 — detects compiler/codegen changes even during
  development when the displayed package version does not change;
- remote monolithic artifact presence;
- process-image input/output sizes;
- the runtime library closure hash.

The printable `tplcc_version` is retained for display, but the executable hash
is the update input. This avoids the common development failure mode in which
`0.1.0` is rebuilt with meaningful compiler changes while its version string
remains unchanged.

A changed source project alone does not force a runtime replacement. Logic is
a package deployment concern. If the runtime layer is already current,
`remote_deploy` is a no-op and the subsequent logic deploy remains in-process.

## 5. Runtime replacement sequence

When a runtime/compiler/image/artifact update is required:

1. compile the current project as a monolithic `.tplx` locally;
2. if a live boot generation exists remotely, fetch it and compile migration
   metadata with `--change-against`;
3. scan the artifact's `ldd` closure locally, build a content-addressed library
   bundle including the dynamic loader, and upload only missing immutable
   artifacts/bundles;
4. install/refresh the user service when systemd is available;
5. freeze live program state through the forwarded ctl socket and copy that
   freeze to an immutable rollback snapshot the successor cannot rewrite;
6. stage the original freeze path in `run/<name>.resume`;
7. atomically switch the desired metadata — artifact, matching library
   closure, compiler/runtime identity, image sizing — stop the predecessor,
   and start the successor;
8. the successor consumes the resume file exactly once before `exec` and starts
   with `--resume-required`;
9. wait for ctl health. If the successor never becomes healthy, the orchestrator
   attempts to restore the previous immutable artifact with its recorded
   library closure using the preserved rollback snapshot and reports the
   rollback result explicitly.

The exact-once file is important: after the successor has resumed and advanced
state, a later crash restart must boot the current boot generation rather than
rewind to the replacement freeze again.

Artifact identity is metadata- and content-address based. In particular, when
launched through its bundled loader, `/proc/<pid>/exe` names `ld.so`, not the
`.tplx`; the agent therefore validates the artifact path in the process command
line and hashes the immutable artifact file instead of hashing the loader.

Runtime replacement is intentionally distinct from logic update. A normal
WebUI deploy still stops/prepares/starts the selected logic package and resets
cyclic state after confirmation. State-preserving logic changes remain the
online-change/shadow-run feature; freeze/resume process replacement is for the
runtime/engine layer.

## 6. WebUI workflow

Configure → Target contains the SSH target card:

- enable **use this SSH target for deploys**;
- enter `user@host`, a plain host, or an OpenSSH config alias;
- optionally set port and a local identity-file path;
- choose an instance name (default: project name);
- opt into `acceptNew` only when trust-on-first-use is acceptable;
- press **connect**.

A successful connect installs/refreshes the rootless agent, copies
`tplc-image`, probes the host, and opens the ctl tunnel. The browser then
closes/reopens its `/ws` connection because ctl transport binding is selected
when that socket is created. Target switching invalidates the WebUI's
same-artifact deploy cache so a package deployed on one machine is not
mistaken for already deployed on another.

The normal **start/restart** flow is automatic from then on:

1. ensure/reconnect the configured target;
2. build or reuse the current package;
3. check/update the remote runtime;
4. deploy the program package through the forwarded ctl socket;
5. activate it and refresh status.

The status table shows host/kernel/architecture, pid and artifact hash,
supervision mode and linger state, runtime-core currency, compiler version/hash,
effective ctl endpoint, and the last deployment log. **update runtime** runs the
machine-layer check without waiting for the next program deploy.
**disconnect** closes only the SSH ctl tunnel; it deliberately does not stop the
remote PLC.

## 7. Meta-op surface

The implementation lives behind `/ws` JSON meta-ops:

- `remote_connect` — `{destination, port?, identity?, acceptNew?, name?}`;
- `remote_status` — current target/probe/tunnel state;
- `remote_disconnect` — close tunnel and restore the local effective ctl path;
- `remote_deploy` — `{files[], deployMap?}`; compile/install/update/start the
  remote runtime as needed.

These ops are backend implementation details rather than a stable scripting
API. User-facing operation is the WebUI target card; lower-level ctl operation
remains `tplc ctl` against the forwarded socket.

## 8. Failure behavior and limitations

- SSH/authentication/host-key failure is reported verbatim (truncated) in the
  target card; no password prompt is attempted.
- Architecture mismatch fails before upload.
- A missing library in the local monolith closure fails before upload with the
  library names.
- Compile failure prevents any remote process change.
- Freeze failure prevents the metadata switch and leaves the predecessor
  running.
- If a successor fails health verification, rollback is attempted and both the
  original failure and rollback outcome are reported. Rollback is best-effort:
  it cannot manufacture a healthy host when the previous artifact or library
  closure has itself been damaged.
- If the tunnel process exits, status becomes `configured, tunnel down`;
  reconnecting does not stop the remote PLC.
- `nohup` fallback means no crash or reboot supervision. The UI exposes that
  state instead of hiding it.
- Connect/disconnect/runtime-update operations are serialized inside one
  `tplc serve` process. Independent serve processes or operators can still
  race the same remote instance and must be avoided by site practice.
- Immutable artifact/library caches are not garbage-collected automatically
  yet: shared content addressing makes deletion unsafe without cross-instance
  reference tracking. Operators can prune unreferenced hashes manually after
  confirming no instance metadata still names them.
- Cross-architecture deployment, password authentication, privileged raw-NIC
  provisioning, and remote package signing policy configuration are outside
  the current automatic scope.

## 9. Verification

Focused automated coverage:

- `compiler/tplc` unit tests: probe parsing, `ldd` parsing, target validation,
  shell-script syntax, systemd-unit invariants;
- `tests/serve/remote_ssh_e2e.sh`: passwordless localhost SSH install,
  fingerprinted no-op deploy, ctl package deploy through the tunnel,
  freeze/resume process replacement with internal program-state continuity
  proven through the tunneled debug channel, induced successor-artifact
  failure with predecessor rollback from the preserved freeze snapshot,
  systemd crash restart, and ssh tunnel cleanup on serve shutdown. The test
  exits 77 when localhost SSH or the toolchain is unavailable;
- WebUI `remote-deploy.test.ts`: connect → compile → runtime update → ctl
  deploy ordering, and reuse of an already-active backend target.

The localhost e2e proves the transport/orchestration mechanics but is not a
substitute for a heterogeneous hardware field trial. Raw EtherCAT privilege
provisioning and non-systemd hosts require target-specific validation.
