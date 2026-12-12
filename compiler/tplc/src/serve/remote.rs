//! SSH-managed remote PLC targets for `tplc serve`.
//!
//! The remote host stays deliberately thin: OpenSSH is the transport and
//! authentication boundary, a tiny rootless shell agent manages files/processes
//! under ~/.local/share/tplc-remote, and ctl is reached through an SSH
//! unix-socket forward. Runtime upgrades are monolithic executable
//! replacements using the runtime's freeze/resume handoff; logic upgrades then
//! use the ordinary ctl package hot path.

use super::*;
use sha2::{Digest, Sha256};
use std::os::unix::fs::PermissionsExt;
use std::time::{Duration, Instant};

const AGENT_VERSION: u32 = 12;
const REMOTE_ROOT_REL: &str = ".local/share/tplc-remote";

pub(crate) const AGENT_SH: &str = r####"#!/bin/sh
# tplc remote target agent — line-oriented, rootless, no secrets.
# systemd --user is used when available for crash/reboot supervision; otherwise
# the agent falls back to a detached nohup process and reports that honestly.
AGENT_VERSION=12
ROOT=${TPLC_REMOTE_ROOT:-$HOME/.local/share/tplc-remote}
CMD=${1:-probe}
NAME=$(printf '%s' "${2:-main}" | tr -c 'A-Za-z0-9_.-' '_')
RUN="$ROOT/run"
STATE="$ROOT/state"
ARTS="$ROOT/artifacts"
PKGS="$ROOT/packages/$NAME"
SIM="$ROOT/sim/$NAME"
RETAIN="$ROOT/retain/$NAME"
RUNBOOK="$ROOT/runbook/$NAME"
CTL="$RUN/$NAME.ctl"
FREEZE="$RUN/$NAME.freeze"
RESUMEF="$RUN/$NAME.resume"
PIDF="$RUN/$NAME.pid"
LOG="$RUN/$NAME.log"
IMAGE="/tplc-r-$NAME"
UNIT="tplc-$NAME.service"
UNITDIR="$HOME/.config/systemd/user"
UNITPATH="$UNITDIR/$UNIT"

prepare_dirs() {
    mkdir -p "$ROOT/bin" "$RUN" "$STATE" "$ARTS" "$PKGS" "$SIM" "$RETAIN" "$RUNBOOK" "$ROOT/lib"
    [ -f "$SIM/buses.json" ] || printf '{"buses":[]}\n' > "$SIM/buses.json"
    [ -f "$SIM/deploy.map" ] || : > "$SIM/deploy.map"
}

sha256_file() {
    [ -f "$1" ] || [ -e "$1" ] || return 0
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" 2>/dev/null | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" 2>/dev/null | awk '{print $1}'
    fi
}

state_get() {
    [ -f "$STATE/$NAME.state" ] && sed -n "s/^$1=//p" "$STATE/$NAME.state" | tail -1
}

lib_dir() {
    h=$(state_get libs_sha)
    if [ -n "$h" ] && [ -d "$ROOT/lib/$h" ]; then
        printf '%s' "$ROOT/lib/$h"
    else
        printf '%s' "$ROOT/lib/current"
    fi
}

read_pid() {
    p=$(cat "$PIDF" 2>/dev/null || printf '0')
    case "$p" in ''|*[!0-9]*) p=0 ;; esac
    printf '%s' "$p"
}

live_pid() {
    [ "$1" -gt 0 ] 2>/dev/null && kill -0 "$1" 2>/dev/null
}

systemd_available() {
    command -v systemctl >/dev/null 2>&1 && systemctl --user show-environment >/dev/null 2>&1
}

bootgen_path() {
    if [ -f "$PKGS/bootgen.tplc" ]; then
        printf '%s' "$PKGS/bootgen.tplc"
        return 0
    fi
    latest=$(ls -t "$PKGS"/bootgen-*.tplc 2>/dev/null | head -1)
    [ -n "$latest" ] && printf '%s' "$latest"
}

# Build the runtime argv in positional parameters. Quoting here is the reason
# the agent supports home directories with spaces despite being a shell script.
set_runtime_args() {
    exe=$1
    resume=$2
    set -- "$exe" \
        --image "$IMAGE" \
        --ctl "$CTL" \
        --packages "$PKGS" \
        --retain "$RETAIN" \
        --freeze "$FREEZE" \
        --runbook "$RUNBOOK" \
        --instance "$NAME" \
        --simdir "$SIM" \
        --ec-buses "$SIM/buses.json" \
        --ec-map "$SIM/deploy.map"
    if [ -n "$resume" ]; then
        set -- "$@" --resume-required "$resume"
    fi
    # POSIX shell has no way to return positional parameters from a function
    # without affecting the caller — this function is intentionally inlined by
    # the two launch sites below instead of being called.  It is kept as a
    # comment template; do not execute it.
    return 1
}

launch_detached() {
    artifact_sha=$1
    resume=$2
    exe="$ARTS/$artifact_sha.tplx"
    lib=$(lib_dir)
    ld="$lib/ld.so"
    set -- "$exe" \
        --image "$IMAGE" \
        --ctl "$CTL" \
        --packages "$PKGS" \
        --retain "$RETAIN" \
        --freeze "$FREEZE" \
        --runbook "$RUNBOOK" \
        --instance "$NAME" \
        --simdir "$SIM" \
        --ec-buses "$SIM/buses.json" \
        --ec-map "$SIM/deploy.map"
    if [ -n "$resume" ]; then
        set -- "$@" --resume-required "$resume"
    fi
    if [ -x "$ld" ]; then
        nohup "$ld" --library-path "$lib" "$@" </dev/null >>"$LOG" 2>&1 &
    else
        nohup "$@" </dev/null >>"$LOG" 2>&1 &
    fi
    printf '%s' "$!" > "$PIDF"
}

create_image() {
    in_sz=$1
    out_sz=$2
    img="$ROOT/bin/tplc-image"
    lib=$(lib_dir)
    ld="$lib/ld.so"
    [ -x "$img" ] || return 0
    if [ -x "$ld" ]; then
        "$ld" --library-path "$lib" "$img" create "$IMAGE" "$in_sz" "$out_sz" >/dev/null 2>&1 || true
    else
        "$img" create "$IMAGE" "$in_sz" "$out_sz" >/dev/null 2>&1 || true
    fi
}

wait_ctl_socket() {
    pid=$1
    n=0
    while [ "$n" -lt 80 ]; do
        [ -S "$CTL" ] && return 0
        [ "$pid" = 0 ] || live_pid "$pid" || return 1
        n=$((n + 1))
        sleep 0.1 2>/dev/null || sleep 1
    done
    return 1
}

case "$CMD" in
prepare)
    prepare_dirs
    ;;
probe)
    prepare_dirs
    pid=$(read_pid)
    live_pid "$pid" || pid=0
    artifact=$(state_get artifact_sha)
    exe_sha=
    if [ "$pid" -gt 0 ] && [ -e "/proc/$pid/exe" ] && [ -n "$artifact" ]; then
        expected="$ARTS/$artifact.tplx"
        # A monolith launched through its private dynamic loader has
        # /proc/pid/exe → ld.so, not the artifact. The artifact identity is
        # therefore authoritative only when the exact artifact path appears
        # in argv; this also detects pid reuse/manual process substitution.
        if tr '\0' '\n' < "/proc/$pid/cmdline" 2>/dev/null | grep -Fqx "$expected"; then
            exe_sha=$(sha256_file "$expected")
        fi
    fi
    core=$(state_get runtime_core)
    tplccv=$(state_get tplcc_version)
    compilersha=$(state_get compiler_sha)
    libs=$(state_get libs_sha)
    image_in=$(state_get image_in)
    image_out=$(state_get image_out)
    image_sha=$(sha256_file "$ROOT/bin/tplc-image")
    libs_present=0
    [ -n "$libs" ] && [ -x "$ROOT/lib/$libs/ld.so" ] && libs_present=1
    present=0
    artifact_file_sha=
    if [ -n "$artifact" ] && [ -x "$ARTS/$artifact.tplx" ]; then
        artifact_file_sha=$(sha256_file "$ARTS/$artifact.tplx")
        [ "$artifact_file_sha" = "$artifact" ] && present=1
    fi
    bg=$(bootgen_path)
    supervisor=nohup
    systemd=0
    if systemd_available; then
        systemd=1
        [ -f "$UNITPATH" ] && supervisor=systemd-user
    fi
    linger=unknown
    user_name=$(id -un 2>/dev/null)
    if command -v loginctl >/dev/null 2>&1 && [ -n "$user_name" ]; then
        linger=$(loginctl show-user "$user_name" -p Linger 2>/dev/null | sed -n 's/^Linger=//p')
        [ -n "$linger" ] || linger=unknown
    fi
    printf 'agent_version=%s\n' "$AGENT_VERSION"
    printf 'root=%s\n' "$ROOT"
    printf 'uname_machine=%s\n' "$(uname -m 2>/dev/null)"
    printf 'uname_kernel=%s\n' "$(uname -sr 2>/dev/null)"
    printf 'pid=%s\n' "$pid"
    printf 'exe_sha256=%s\n' "$exe_sha"
    printf 'artifact_sha=%s\n' "$artifact"
    printf 'artifact_file_sha=%s\n' "$artifact_file_sha"
    printf 'artifact_present=%s\n' "$present"
    printf 'runtime_core=%s\n' "$core"
    printf 'tplcc_version=%s\n' "$tplccv"
    printf 'compiler_sha=%s\n' "$compilersha"
    printf 'libs_sha=%s\n' "$libs"
    printf 'libs_present=%s\n' "$libs_present"
    printf 'image_in=%s\n' "$image_in"
    printf 'image_out=%s\n' "$image_out"
    printf 'image_sha=%s\n' "$image_sha"
    printf 'ctl_present=%s\n' "$([ -S "$CTL" ] && printf 1 || printf 0)"
    printf 'ctl_path=%s\n' "$CTL"
    printf 'freeze_path=%s\n' "$FREEZE"
    printf 'log_path=%s\n' "$LOG"
    printf 'bootgen_path=%s\n' "$bg"
    printf 'systemd_user=%s\n' "$systemd"
    printf 'supervisor=%s\n' "$supervisor"
    printf 'linger=%s\n' "$linger"
    ;;
install_service)
    prepare_dirs
    if ! systemd_available; then
        printf 'supervisor=nohup\n'
        exit 0
    fi
    mkdir -p "$UNITDIR"
    cat > "$UNITPATH.tmp" <<EOF
[Unit]
Description=TetherPLC remote instance $NAME
After=default.target
StartLimitIntervalSec=60
StartLimitBurst=5

[Service]
Type=simple
ExecStart=/bin/sh -c 'exec "\$HOME/.local/share/tplc-remote/bin/agent.sh" run $NAME'
Restart=always
RestartSec=1s
KillSignal=SIGTERM
TimeoutStopSec=8
NoNewPrivileges=true
PrivateTmp=true

[Install]
WantedBy=default.target
EOF
    mv "$UNITPATH.tmp" "$UNITPATH"
    systemctl --user daemon-reload >/dev/null 2>&1 || true
    systemctl --user enable "$UNIT" >/dev/null 2>&1 || true
    printf 'supervisor=systemd-user\n'
    ;;
run)
    prepare_dirs
    artifact=$(state_get artifact_sha)
    [ -n "$artifact" ] || { echo "run: no artifact metadata" >&2; exit 2; }
    exe="$ARTS/$artifact.tplx"
    [ -x "$exe" ] || { echo "run: missing artifact $exe" >&2; exit 2; }
    in_sz=$(state_get image_in); out_sz=$(state_get image_out)
    in_sz=${in_sz:-64}; out_sz=${out_sz:-64}
    create_image "$in_sz" "$out_sz"
    resume=
    if [ -s "$RESUMEF" ]; then
        resume=$(cat "$RESUMEF" 2>/dev/null)
        # Exact-once handoff: consume the file before exec so a crash restart
        # never rewinds state the successor already advanced.
        : > "$RESUMEF"
    fi
    lib=$(lib_dir)
    ld="$lib/ld.so"
    set -- "$exe" \
        --image "$IMAGE" \
        --ctl "$CTL" \
        --packages "$PKGS" \
        --retain "$RETAIN" \
        --freeze "$FREEZE" \
        --runbook "$RUNBOOK" \
        --instance "$NAME" \
        --simdir "$SIM" \
        --ec-buses "$SIM/buses.json" \
        --ec-map "$SIM/deploy.map"
    if [ -n "$resume" ]; then
        set -- "$@" --resume-required "$resume"
    fi
    printf '%s' "$$" > "$PIDF"
    exec >>"$LOG" 2>&1
    if [ -x "$ld" ]; then
        exec "$ld" --library-path "$lib" "$@"
    fi
    exec "$@"
    ;;
start)
    prepare_dirs
    artifact_sha=${3:-}
    in_sz=${4:-64}
    out_sz=${5:-64}
    resume=${6:-}
    [ -n "$artifact_sha" ] || artifact_sha=$(state_get artifact_sha)
    [ -n "$artifact_sha" ] || exit 2
    exe="$ARTS/$artifact_sha.tplx"
    [ -x "$exe" ] || { echo "missing artifact $exe" >&2; exit 2; }
    create_image "$in_sz" "$out_sz"
    pid=$(read_pid)
    if live_pid "$pid"; then
        exit 0
    fi
    if systemd_available && [ -f "$UNITPATH" ]; then
        systemctl --user reset-failed "$UNIT" >/dev/null 2>&1 || true
        systemctl --user start "$UNIT" || exit 1
        wait_ctl_socket 0 || {
            echo "runtime did not create ctl socket; last log lines:" >&2
            tail -20 "$LOG" >&2 2>/dev/null
            exit 1
        }
        exit 0
    fi
    launch_detached "$artifact_sha" "$resume"
    pid=$(read_pid)
    wait_ctl_socket "$pid" || {
        echo "runtime did not create ctl socket; last log lines:" >&2
        tail -20 "$LOG" >&2 2>/dev/null
        exit 1
    }
    ;;
stop)
    pid=$(read_pid)
    svc_pid=0
    if systemd_available && [ -f "$UNITPATH" ]; then
        svc_pid=$(systemctl --user show -p MainPID --value "$UNIT" 2>/dev/null)
        case "$svc_pid" in ''|*[!0-9]*) svc_pid=0 ;; esac
        systemctl --user stop "$UNIT" >/dev/null 2>&1 || true
    fi
    # A pre-service/no-hup process is not killed by systemctl stop even after
    # the unit has been installed. Kill it only when it is not the service's
    # own main pid; killing a systemd-managed child directly would look like a
    # crash and race Restart=on-failure.
    if [ "$pid" -gt 0 ] && [ "$pid" != "$svc_pid" ] && live_pid "$pid"; then
        kill "$pid" 2>/dev/null || true
    fi
    n=0
    while [ "$n" -lt 80 ] && live_pid "$pid"; do
        n=$((n + 1))
        sleep 0.1 2>/dev/null || sleep 1
    done
    if live_pid "$pid"; then
        kill -9 "$pid" 2>/dev/null || true
        sleep 0.2 2>/dev/null || true
    fi
    : > "$PIDF"
    ;;
note)
    prepare_dirs
    {
        printf 'artifact_sha=%s\n' "${3:-}"
        printf 'runtime_core=%s\n' "${4:-}"
        printf 'tplcc_version=%s\n' "${5:-}"
        printf 'libs_sha=%s\n' "${6:-}"
        printf 'compiler_sha=%s\n' "${7:-}"
        printf 'image_in=%s\n' "${8:-64}"
        printf 'image_out=%s\n' "${9:-64}"
        printf 'noted_at=%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null)"
    } > "$STATE/$NAME.state.tmp"
    mv "$STATE/$NAME.state.tmp" "$STATE/$NAME.state"
    ;;
bootgen)
    bootgen_path
    ;;
*)
    echo "unknown agent command $CMD" >&2
    exit 2
    ;;
esac
"####;

#[derive(Clone, Debug, serde::Serialize)]
pub(crate) struct RemoteTargetCfg {
    pub destination: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub port: Option<u16>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub identity: Option<String>,
    pub accept_new: bool,
    pub name: String,
}

#[derive(Clone, Debug, Default, serde::Serialize)]
pub(crate) struct RemoteProbe {
    pub agent_version: u32,
    pub root: String,
    pub uname_machine: String,
    pub uname_kernel: String,
    pub pid: u32,
    pub exe_sha256: String,
    pub artifact_sha: String,
    pub artifact_file_sha: String,
    pub artifact_present: bool,
    pub runtime_core: String,
    pub tplcc_version: String,
    pub compiler_sha: String,
    pub libs_sha: String,
    pub libs_present: bool,
    pub image_in: u32,
    pub image_out: u32,
    pub image_sha: String,
    pub ctl_present: bool,
    pub ctl_path: String,
    pub freeze_path: String,
    pub log_path: String,
    pub bootgen_path: String,
    pub systemd_user: bool,
    pub supervisor: String,
    pub linger: String,
}

pub(crate) struct RemoteManager {
    pub target: Option<RemoteTargetCfg>,
    pub tunnel: Option<Child>,
    pub tunnel_ctl: Option<String>,
    pub tunnel_log: Option<PathBuf>,
    pub probe: Option<RemoteProbe>,
    pub last_error: String,
}

impl Default for RemoteManager {
    fn default() -> Self {
        Self {
            target: None,
            tunnel: None,
            tunnel_ctl: None,
            tunnel_log: None,
            probe: None,
            last_error: String::new(),
        }
    }
}

fn sha256_hex(bytes: &[u8]) -> String {
    let d = Sha256::digest(bytes);
    d.iter().map(|b| format!("{b:02x}")).collect()
}

fn sha256_file(path: &Path) -> Result<String, String> {
    let b = std::fs::read(path).map_err(|e| format!("read {}: {e}", path.display()))?;
    Ok(sha256_hex(&b))
}

fn shq(s: &str) -> String {
    format!("'{}'", s.replace('\'', "'\\''"))
}

fn valid_name(s: &str) -> String {
    let mut out = String::new();
    for c in s.chars() {
        if c.is_ascii_alphanumeric() || c == '_' || c == '.' || c == '-' {
            out.push(c);
        } else {
            out.push('_');
        }
    }
    if out.is_empty() {
        "main".into()
    } else {
        out
    }
}

fn expand_home(p: &str) -> String {
    if p == "~" || p.starts_with("~/") {
        if let Some(h) = std::env::var_os("HOME") {
            return format!("{}{}", PathBuf::from(h).display(), &p[1..]);
        }
    }
    p.into()
}

pub(crate) fn parse_remote_target(req: &serde_json::Value) -> Result<RemoteTargetCfg, String> {
    let destination = req
        .get("destination")
        .or_else(|| req.get("host"))
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .trim()
        .to_string();
    if destination.is_empty()
        || destination.starts_with('-')
        || destination.chars().any(|c| {
            c.is_whitespace()
                || c.is_control()
                || matches!(
                    c,
                    ';' | '&' | '|' | '$' | '`' | '(' | ')' | '<' | '>' | '\\' | '\'' | '"'
                )
        })
    {
        return Err(
            "remote target needs a destination like user@host or an ssh config alias".into(),
        );
    }
    let port = match req.get("port") {
        None | Some(serde_json::Value::Null) => None,
        Some(v) if v.as_str().is_some_and(|s| s.trim().is_empty()) => None,
        Some(v) => {
            let n = v
                .as_u64()
                .or_else(|| v.as_str().and_then(|s| s.trim().parse::<u64>().ok()))
                .ok_or("remote port must be a number")?;
            if n == 0 || n > 65535 {
                return Err("remote port must be 1..65535".into());
            }
            Some(n as u16)
        }
    };
    let identity = req
        .get("identity")
        .and_then(|v| v.as_str())
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .map(expand_home);
    if let Some(id) = &identity {
        if !Path::new(id).is_file() {
            return Err(format!("ssh identity file not found: {id}"));
        }
    }
    let name = valid_name(
        req.get("name")
            .and_then(|v| v.as_str())
            .unwrap_or("main")
            .trim(),
    );
    Ok(RemoteTargetCfg {
        destination,
        port,
        identity,
        accept_new: req
            .get("acceptNew")
            .or_else(|| req.get("accept_new"))
            .and_then(|v| v.as_bool())
            .unwrap_or(false),
        name,
    })
}

fn ssh_cmd(
    t: &RemoteTargetCfg,
    remote: &str,
    input: Option<&[u8]>,
    secs: u64,
) -> Result<std::process::Output, String> {
    let mut c = Command::new("timeout");
    c.arg(format!("{secs}s")).arg("ssh");
    c.args([
        "-o",
        "BatchMode=yes",
        "-o",
        "ConnectTimeout=8",
        "-o",
        "LogLevel=ERROR",
        "-o",
        "ServerAliveInterval=15",
    ]);
    if t.accept_new {
        c.args(["-o", "StrictHostKeyChecking=accept-new"]);
    }
    if let Some(p) = t.port {
        c.arg("-p").arg(p.to_string());
    }
    if let Some(id) = &t.identity {
        c.arg("-i").arg(id);
    }
    c.arg(&t.destination).arg(remote);
    match input {
        Some(_) => c.stdin(Stdio::piped()),
        None => c.stdin(Stdio::null()),
    };
    c.stdout(Stdio::piped()).stderr(Stdio::piped());
    let mut child = c.spawn().map_err(|e| format!("spawn ssh: {e}"))?;
    if let Some(bytes) = input {
        child
            .stdin
            .as_mut()
            .ok_or("ssh stdin unavailable")?
            .write_all(bytes)
            .map_err(|e| format!("ssh upload stdin: {e}"))?;
    }
    let out = child
        .wait_with_output()
        .map_err(|e| format!("wait ssh: {e}"))?;
    if out.status.success() {
        return Ok(out);
    }
    let mut err = String::from_utf8_lossy(&out.stderr).trim().to_string();
    if err.is_empty() {
        err = String::from_utf8_lossy(&out.stdout).trim().to_string();
    }
    if err.len() > 1800 {
        err.truncate(1800);
        err.push_str("…");
    }
    if out.status.code() == Some(124) {
        err = format!("ssh operation timed out after {secs}s. {err}");
    }
    if err.is_empty() {
        err = format!("ssh exited with status {}", out.status);
    }
    Err(err)
}

fn write_remote(
    t: &RemoteTargetCfg,
    path: &str,
    bytes: &[u8],
    mode: &str,
    secs: u64,
) -> Result<(), String> {
    let q = shq(path);
    let cmd = format!(
        "d=$(dirname {q}); mkdir -p \"$d\" && cat > {q}.tmp && chmod {mode} {q}.tmp && mv {q}.tmp {q}"
    );
    ssh_cmd(t, &cmd, Some(bytes), secs).map(|_| ())
}

fn read_remote(t: &RemoteTargetCfg, path: &str, secs: u64) -> Result<Vec<u8>, String> {
    let out = ssh_cmd(t, &format!("cat {}", shq(path)), None, secs)?;
    Ok(out.stdout)
}

fn copy_remote(t: &RemoteTargetCfg, src: &str, dst: &str) -> Result<(), String> {
    ssh_cmd(t, &format!("cp -- {} {}", shq(src), shq(dst)), None, 15).map(|_| ())
}

fn remove_remote_file(t: &RemoteTargetCfg, path: &str) {
    let _ = ssh_cmd(t, &format!("rm -f -- {}", shq(path)), None, 10);
}

fn install_agent(t: &RemoteTargetCfg) -> Result<(), String> {
    let cmd = format!(
        "R=\"$HOME/{REMOTE_ROOT_REL}\"; mkdir -p \"$R/bin\" && cat > \"$R/bin/agent.sh.tmp\" && chmod 755 \"$R/bin/agent.sh.tmp\" && mv \"$R/bin/agent.sh.tmp\" \"$R/bin/agent.sh\""
    );
    ssh_cmd(t, &cmd, Some(AGENT_SH.as_bytes()), 20).map(|_| ())
}

fn parse_probe(text: &str) -> Result<RemoteProbe, String> {
    let mut p = RemoteProbe::default();
    for line in text.lines() {
        let Some((k, v)) = line.split_once('=') else {
            continue;
        };
        match k {
            "agent_version" => p.agent_version = v.parse().unwrap_or(0),
            "root" => p.root = v.into(),
            "uname_machine" => p.uname_machine = v.into(),
            "uname_kernel" => p.uname_kernel = v.into(),
            "pid" => p.pid = v.parse().unwrap_or(0),
            "exe_sha256" => p.exe_sha256 = v.into(),
            "artifact_sha" => p.artifact_sha = v.into(),
            "artifact_file_sha" => p.artifact_file_sha = v.into(),
            "artifact_present" => p.artifact_present = v == "1",
            "runtime_core" => p.runtime_core = v.into(),
            "tplcc_version" => p.tplcc_version = v.into(),
            "compiler_sha" => p.compiler_sha = v.into(),
            "libs_sha" => p.libs_sha = v.into(),
            "libs_present" => p.libs_present = v == "1",
            "image_in" => p.image_in = v.parse().unwrap_or(0),
            "image_out" => p.image_out = v.parse().unwrap_or(0),
            "image_sha" => p.image_sha = v.into(),
            "ctl_present" => p.ctl_present = v == "1",
            "ctl_path" => p.ctl_path = v.into(),
            "freeze_path" => p.freeze_path = v.into(),
            "log_path" => p.log_path = v.into(),
            "bootgen_path" => p.bootgen_path = v.into(),
            "systemd_user" => p.systemd_user = v == "1",
            "supervisor" => p.supervisor = v.into(),
            "linger" => p.linger = v.into(),
            _ => {}
        }
    }
    if p.root.is_empty() {
        return Err(format!("remote agent probe returned no root: {text}"));
    }
    Ok(p)
}

fn agent(
    t: &RemoteTargetCfg,
    root: Option<&str>,
    args: &str,
    secs: u64,
) -> Result<std::process::Output, String> {
    let cmd = if let Some(root) = root {
        format!("{} {}", shq(&format!("{root}/bin/agent.sh")), args)
    } else {
        format!("\"$HOME/{REMOTE_ROOT_REL}/bin/agent.sh\" {args}")
    };
    ssh_cmd(t, &cmd, None, secs)
}

fn probe_remote(t: &RemoteTargetCfg) -> Result<RemoteProbe, String> {
    let qname = shq(&t.name);
    let prep = agent(t, None, &format!("prepare {qname}"), 20)
        .map_err(|e| format!("remote prepare: {e}"))?;
    let _ = prep;
    let out =
        agent(t, None, &format!("probe {qname}"), 20).map_err(|e| format!("remote probe: {e}"))?;
    let text = String::from_utf8_lossy(&out.stdout);
    let p = parse_probe(&text)?;
    if p.agent_version != AGENT_VERSION {
        return Err(format!(
            "remote agent version mismatch: got {}, expected {AGENT_VERSION}",
            p.agent_version
        ));
    }
    Ok(p)
}

fn local_machine() -> String {
    std::env::consts::ARCH.to_string()
}

fn tunnel_base_dir() -> PathBuf {
    if let Some(d) = std::env::var_os("XDG_RUNTIME_DIR") {
        return PathBuf::from(d).join("tplc-remote");
    }
    if let Some(d) = std::env::var_os("HOME") {
        return PathBuf::from(d).join(".cache/tplc/remote/run");
    }
    std::env::temp_dir().join("tplc-remote")
}

fn tunnel_socket_name(t: &RemoteTargetCfg) -> String {
    let key = format!("{}:{}:{}", t.destination, t.port.unwrap_or(22), t.name);
    let h = sha256_hex(key.as_bytes());
    let file = format!("tplc-ssh-{}-{}.ctl", std::process::id(), &h[..12]);
    let path = tunnel_base_dir().join(&file);
    /* AF_UNIX names are short (commonly 108 bytes). A very long HOME must not
    make tunneling impossible; /tmp is the documented compatibility fallback. */
    if path.as_os_str().len() < 96 {
        return path.display().to_string();
    }
    format!("/tmp/{file}")
}

fn spawn_tunnel(t: &RemoteTargetCfg, remote_ctl: &str) -> Result<(Child, String, PathBuf), String> {
    let local = tunnel_socket_name(t);
    if let Some(parent) = Path::new(&local).parent() {
        std::fs::create_dir_all(parent).map_err(|e| format!("mkdir {}: {e}", parent.display()))?;
        let mut pm = std::fs::metadata(parent)
            .map_err(|e| format!("stat {}: {e}", parent.display()))?
            .permissions();
        pm.set_mode(0o700);
        let _ = std::fs::set_permissions(parent, pm);
    }
    let _ = std::fs::remove_file(&local);
    let log = std::env::temp_dir().join(format!(
        "tplc-ssh-tunnel-{}-{}.log",
        std::process::id(),
        &sha256_hex(t.destination.as_bytes())[..8]
    ));
    let logf =
        std::fs::File::create(&log).map_err(|e| format!("tunnel log {}: {e}", log.display()))?;

    let mut ssh_args: Vec<std::ffi::OsString> = [
        "-N",
        "-T",
        "-o",
        "BatchMode=yes",
        "-o",
        "ConnectTimeout=8",
        "-o",
        "ExitOnForwardFailure=yes",
        "-o",
        "StreamLocalBindUnlink=yes",
        "-o",
        "ServerAliveInterval=15",
        "-o",
        "LogLevel=ERROR",
    ]
    .iter()
    .map(std::ffi::OsString::from)
    .collect();
    if t.accept_new {
        ssh_args.push("-o".into());
        ssh_args.push("StrictHostKeyChecking=accept-new".into());
    }
    if let Some(p) = t.port {
        ssh_args.push("-p".into());
        ssh_args.push(p.to_string().into());
    }
    if let Some(id) = &t.identity {
        ssh_args.push("-i".into());
        ssh_args.push(id.into());
    }
    ssh_args.push("-L".into());
    ssh_args.push(format!("{local}:{remote_ctl}").into());
    ssh_args.push((&t.destination).into());

    /* Rust's child handle is a tiny POSIX supervisor shell, not ssh itself.
    The watcher monitors both the owning serve pid and the supervisor shell.
    PR_SET_PDEATHSIG cannot be used here: on Linux it is thread-parent based,
    while serve accepts websockets on short-lived worker threads. This wrapper
    therefore provides the same no-orphan invariant portably, and also reaps
    ssh if the supervisor itself is SIGKILLed. */
    let wrapper = r#"owner=$PPID
runner=$$
ssh "$@" &
child=$!
(
    while kill -0 "$owner" 2>/dev/null && kill -0 "$runner" 2>/dev/null; do
        sleep 2 2>/dev/null || sleep 1
    done
    kill "$child" 2>/dev/null
) &
watcher=$!
trap 'kill "$child" "$watcher" 2>/dev/null; exit 0' TERM INT HUP
wait "$child"
st=$?
kill "$watcher" 2>/dev/null
exit "$st"
"#;
    let mut c = Command::new("sh");
    c.arg("-c").arg(wrapper).arg("tplc-ssh-tunnel");
    for a in ssh_args {
        c.arg(a);
    }
    c.stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::from(logf));
    let mut child = c.spawn().map_err(|e| format!("ssh tunnel spawn: {e}"))?;
    let dl = Instant::now() + Duration::from_secs(8);
    while Instant::now() < dl {
        if Path::new(&local).exists() {
            return Ok((child, local, log));
        }
        if let Ok(Some(st)) = child.try_wait() {
            let msg = std::fs::read_to_string(&log).unwrap_or_default();
            return Err(format!(
                "ssh tunnel exited ({st}): {}",
                msg.trim().chars().take(1200).collect::<String>()
            ));
        }
        std::thread::sleep(Duration::from_millis(100));
    }
    terminate_child(&mut child);
    Err(format!(
        "ssh tunnel did not create {local}; log: {}",
        std::fs::read_to_string(&log).unwrap_or_default().trim()
    ))
}

fn terminate_child(c: &mut Child) {
    unsafe {
        libc::kill(c.id() as libc::pid_t, libc::SIGTERM);
    }
    let dl = Instant::now() + Duration::from_millis(1500);
    while Instant::now() < dl {
        if matches!(c.try_wait(), Ok(Some(_))) {
            return;
        }
        std::thread::sleep(Duration::from_millis(40));
    }
    let _ = c.kill();
    let _ = c.wait();
}

fn stop_tunnel(m: &mut RemoteManager) {
    if let Some(mut c) = m.tunnel.take() {
        terminate_child(&mut c);
    }
    if let Some(p) = m.tunnel_ctl.take() {
        let _ = std::fs::remove_file(p);
    }
}

pub(crate) fn remote_active(cfg: &ServeCfg) -> bool {
    cfg.remote.lock().unwrap().target.is_some()
}

pub(crate) fn effective_ctl_sock(cfg: &ServeCfg) -> String {
    let g = cfg.remote.lock().unwrap();
    if g.target.is_some() {
        if let Some(p) = &g.tunnel_ctl {
            return p.clone();
        }
    }
    cfg.ctl_sock.clone()
}

fn target_json(t: &RemoteTargetCfg) -> serde_json::Value {
    serde_json::json!({
        "destination": t.destination,
        "port": t.port,
        "identity": t.identity,
        "acceptNew": t.accept_new,
        "name": t.name,
    })
}

pub(crate) fn remote_status_json(cfg: &ServeCfg) -> serde_json::Value {
    let core = local_runtime_core(cfg).ok();
    let mut g = cfg.remote.lock().unwrap();
    if let Some(c) = g.tunnel.as_mut() {
        if matches!(c.try_wait(), Ok(Some(_))) {
            stop_tunnel(&mut g);
            g.last_error = "ssh tunnel exited".into();
        }
    }
    let effective_ctl = if g.target.is_some() {
        g.tunnel_ctl.clone().unwrap_or_else(|| cfg.ctl_sock.clone())
    } else {
        cfg.ctl_sock.clone()
    };
    serde_json::json!({
        "configured": g.target.is_some(),
        "active": g.target.is_some() && g.tunnel_ctl.is_some(),
        "target": g.target.as_ref().map(target_json),
        "probe": g.probe,
        "local": {
            "tplcVersion": env!("CARGO_PKG_VERSION"),
            "machine": local_machine(),
            "runtimeCore": core.as_ref().map(|c| c.fingerprint.clone()),
            "runtimeCoreInputs": core.as_ref().and_then(|c| c.inputs_sha256.clone()),
            "runtimeCoreManifest": core.as_ref().map(|c| c.path.display().to_string()),
        },
        "effectiveCtl": effective_ctl,
        "lastError": g.last_error,
    })
}

pub(crate) fn do_remote_disconnect(cfg: &ServeCfg) -> serde_json::Value {
    let _op = cfg.remote_ops.lock().unwrap();
    let mut g = cfg.remote.lock().unwrap();
    stop_tunnel(&mut g);
    g.target = None;
    g.probe = None;
    g.last_error.clear();
    serde_json::json!({"ok": true})
}

/// Connect/probe a remote SSH target and make its ctl endpoint the effective
/// backend. This only uses the user's existing OpenSSH configuration, keys and
/// agent; passwords are intentionally unsupported (BatchMode).
pub(crate) fn do_remote_connect(
    cfg: &ServeCfg,
    req: &serde_json::Value,
) -> Result<serde_json::Value, String> {
    let _op = cfg.remote_ops.lock().unwrap();
    let target = parse_remote_target(req)?;
    install_agent(&target).map_err(|e| format!("install remote agent: {e}"))?;
    let probe = probe_remote(&target)?;
    if probe.uname_machine != local_machine() {
        return Err(format!(
            "remote architecture '{}' does not match this serve host '{}' — cross-target monoliths are not supported yet",
            probe.uname_machine,
            local_machine()
        ));
    }
    if !probe.uname_kernel.to_ascii_lowercase().contains("linux") {
        return Err(format!("remote host is not Linux: {}", probe.uname_kernel));
    }

    /* tplc-image is tiny and changes far less often than artifacts, but it is
    part of the managed toolset; hash comparison makes updates deterministic. */
    let image = cfg
        .tools
        .find("tplc-image")
        .ok_or("tplc-image not found — build the runtime tools first")?;
    let image_sha = sha256_file(&image)?;
    if probe.image_sha != image_sha {
        let bytes = std::fs::read(&image).map_err(|e| format!("read {}: {e}", image.display()))?;
        let remote_path = format!("{}/bin/tplc-image", probe.root);
        write_remote(&target, &remote_path, &bytes, "755", 30)
            .map_err(|e| format!("upload tplc-image: {e}"))?;
    }

    /* replacing an existing target first drops its tunnel; the remote process
    itself is deliberately left running (switching a UI must never stop a PLC). */
    let (child, local, log) = spawn_tunnel(&target, &probe.ctl_path)?;
    {
        let mut g = cfg.remote.lock().unwrap();
        stop_tunnel(&mut g);
        g.tunnel = Some(child);
        g.tunnel_ctl = Some(local.clone());
        g.tunnel_log = Some(log);
        g.target = Some(target);
        g.probe = Some(probe);
        g.last_error.clear();
    }
    Ok(remote_status_json(cfg))
}

fn project_image_sizes(cfg: &ServeCfg) -> (u32, u32) {
    cfg.project_root
        .lock()
        .unwrap()
        .as_ref()
        .and_then(|r| crate::project::load(r).ok())
        .map(|p| {
            (
                if p.manifest.image_in == 0 {
                    64
                } else {
                    p.manifest.image_in
                },
                if p.manifest.image_out == 0 {
                    64
                } else {
                    p.manifest.image_out
                },
            )
        })
        .unwrap_or((64, 64))
}

/* -------- runtime-core fingerprint + portable dependency bundle -------- */

struct LocalCore {
    fingerprint: String,
    inputs_sha256: Option<String>,
    path: PathBuf,
}

fn core_manifest_candidates(cfg: &ServeCfg) -> Vec<PathBuf> {
    let mut out = Vec::new();
    if let Some(p) = std::env::var_os("TPLC_RUNTIME_CORE") {
        out.push(PathBuf::from(p));
    }
    if let Some(tplcc) = &cfg.tplcc {
        // <repo>/compiler/target/{debug,release}/tplcc → <repo>
        if let Some(repo) = tplcc
            .parent()
            .and_then(|p| p.parent())
            .and_then(|p| p.parent())
            .and_then(|p| p.parent())
        {
            out.push(repo.join("build/runtime-core/manifest.json"));
        }
    }
    out.push(PathBuf::from("build/runtime-core/manifest.json"));
    out.push(PathBuf::from("/usr/lib/tplc/runtime-core/manifest.json"));
    out
}

fn local_runtime_core(cfg: &ServeCfg) -> Result<LocalCore, String> {
    let mut tried = Vec::new();
    for c in core_manifest_candidates(cfg) {
        let mp = if c.is_dir() {
            c.join("manifest.json")
        } else {
            c
        };
        tried.push(mp.display().to_string());
        if !mp.is_file() {
            continue;
        }
        let text =
            std::fs::read_to_string(&mp).map_err(|e| format!("read {}: {e}", mp.display()))?;
        let v: serde_json::Value =
            serde_json::from_str(&text).map_err(|e| format!("parse {}: {e}", mp.display()))?;
        let linker = v.get("linker").and_then(|x| x.as_str()).unwrap_or("");
        let args: Vec<String> = v
            .get("args")
            .and_then(|x| x.as_array())
            .map(|a| {
                a.iter()
                    .filter_map(|x| x.as_str().map(str::to_string))
                    .collect()
            })
            .unwrap_or_default();
        if linker.is_empty() || args.is_empty() {
            return Err(format!(
                "{}: incomplete runtime-core manifest",
                mp.display()
            ));
        }
        let inputs = v
            .get("inputs_sha256")
            .and_then(|x| x.as_str())
            .map(str::to_string);
        /* same fingerprint algorithm as tplcc::runtime_core — deployment
        comparisons must mean exactly what the monolith cache means. */
        let mut h = Sha256::new();
        h.update(b"tplc.runtime-core.link.v1\0");
        h.update(linker.as_bytes());
        h.update([0]);
        if let Some(fp) = &inputs {
            h.update(fp.as_bytes());
        }
        h.update([0]);
        for a in &args {
            h.update(a.as_bytes());
            h.update([0]);
        }
        let fp = h
            .finalize()
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect::<String>();
        return Ok(LocalCore {
            fingerprint: fp,
            inputs_sha256: inputs,
            path: mp,
        });
    }
    Err(format!(
        "no runtime-core manifest found (tried: {}). Build the runtime core with `python3 tools/make_runtime_core.py` or set TPLC_RUNTIME_CORE",
        tried.join(", ")
    ))
}

fn remote_cache_dir(cfg: &ServeCfg) -> PathBuf {
    if let Some(root) = cfg.project_root.lock().unwrap().as_ref() {
        return root.join(".tplc/cache/remote");
    }
    if let Some(d) = std::env::var_os("XDG_CACHE_HOME") {
        return PathBuf::from(d).join("tplc/remote");
    }
    if let Some(d) = std::env::var_os("HOME") {
        return PathBuf::from(d).join(".cache/tplc/remote");
    }
    std::env::temp_dir().join(format!("tplc-remote-cache-{}", std::process::id()))
}

fn parse_ldd(text: &str) -> (Vec<PathBuf>, Vec<String>) {
    let mut libs = Vec::new();
    let mut missing = Vec::new();
    for line in text.lines() {
        let l = line.trim();
        if l.is_empty() || l.starts_with("linux-vdso") {
            continue;
        }
        if l.contains("not found") {
            missing.push(l.split_whitespace().next().unwrap_or(l).to_string());
            continue;
        }
        let path = if let Some((_, rhs)) = l.split_once("=>") {
            rhs.split_whitespace().find(|x| x.starts_with('/'))
        } else {
            l.split_whitespace().find(|x| x.starts_with('/'))
        };
        if let Some(p) = path {
            let pb = PathBuf::from(p);
            if !libs.contains(&pb) {
                libs.push(pb);
            }
        }
    }
    (libs, missing)
}

fn find_lib(basename: &str) -> Option<PathBuf> {
    for root in [Path::new("/lib"), Path::new("/usr/lib")] {
        let direct = root.join(basename);
        if direct.is_file() {
            return Some(direct);
        }
        if let Ok(rd) = std::fs::read_dir(root) {
            for e in rd.flatten() {
                let p = e.path().join(basename);
                if p.is_file() {
                    return Some(p);
                }
            }
        }
    }
    None
}

/// Copy the monolith's runtime library closure into a content-addressed local
/// bundle and tar it. The remote executes through the bundled dynamic loader,
/// which removes the usual glibc/distribution skew for a same-architecture
/// Linux host. This is not a cross-compile mechanism.
fn make_lib_bundle(exe: &Path, work: &Path) -> Result<(PathBuf, String), String> {
    let out = Command::new("ldd")
        .arg(exe)
        .output()
        .map_err(|e| format!("ldd {}: {e}", exe.display()))?;
    let text = String::from_utf8_lossy(&out.stdout);
    let (libs, missing) = parse_ldd(&text);
    if !missing.is_empty() {
        return Err(format!(
            "monolith has unresolved shared libraries: {}",
            missing.join("; ")
        ));
    }
    if libs.is_empty() {
        return Err(format!("ldd found no libraries for {}", exe.display()));
    }
    let dir = work.join("lib");
    std::fs::create_dir_all(&dir).map_err(|e| format!("mkdir {}: {e}", dir.display()))?;
    let mut entries: Vec<(String, Vec<u8>)> = Vec::new();
    for lib in libs {
        let base = lib
            .file_name()
            .and_then(|s| s.to_str())
            .ok_or_else(|| format!("bad library path {}", lib.display()))?;
        let dest_name = if base.starts_with("ld-") {
            "ld.so"
        } else {
            base
        };
        let bytes =
            std::fs::read(&lib).map_err(|e| format!("read library {}: {e}", lib.display()))?;
        std::fs::write(dir.join(dest_name), &bytes)
            .map_err(|e| format!("write bundle {dest_name}: {e}"))?;
        if dest_name == "ld.so" {
            let mut pm = std::fs::metadata(dir.join(dest_name))
                .map_err(|e| e.to_string())?
                .permissions();
            pm.set_mode(0o755);
            let _ = std::fs::set_permissions(dir.join(dest_name), pm);
        }
        entries.push((dest_name.to_string(), bytes));
    }
    /* glibc loads NSS modules by soname at runtime for users/groups; they are
    not necessarily in ldd's closure. Include them when the build host has them. */
    for nss in ["libnss_files.so.2", "libnss_dns.so.2", "libresolv.so.2"] {
        if entries.iter().any(|(n, _)| n == nss) {
            continue;
        }
        if let Some(p) = find_lib(nss) {
            if let Ok(bytes) = std::fs::read(&p) {
                let _ = std::fs::write(dir.join(nss), &bytes);
                entries.push((nss.into(), bytes));
            }
        }
    }
    entries.sort_by(|a, b| a.0.cmp(&b.0));
    let mut h = Sha256::new();
    h.update(b"tplc-remote-libs-v1\0");
    for (name, bytes) in &entries {
        h.update(name.as_bytes());
        h.update([0]);
        h.update((bytes.len() as u64).to_le_bytes());
        h.update(bytes);
    }
    let hash = h
        .finalize()
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect::<String>();
    let tar = work.join("libs.tar.gz");
    let st = Command::new("tar")
        .arg("-czf")
        .arg(&tar)
        .arg("-C")
        .arg(&dir)
        .arg(".")
        .status()
        .map_err(|e| format!("tar spawn: {e}"))?;
    if !st.success() {
        return Err(format!("tar bundle failed: {st}"));
    }
    Ok((tar, hash))
}

fn upload_artifact(
    t: &RemoteTargetCfg,
    probe: &RemoteProbe,
    sha: &str,
    bytes: &[u8],
    log: &mut Vec<String>,
) -> Result<(), String> {
    if probe.artifact_sha == sha && probe.artifact_present {
        log.push(format!("artifact {sha} already present"));
        return Ok(());
    }
    let path = format!("{}/artifacts/{sha}.tplx", probe.root);
    write_remote(t, &path, bytes, "755", 180).map_err(|e| {
        format!(
            "upload artifact ({:.1} MiB): {e}",
            bytes.len() as f64 / 1048576.0
        )
    })?;
    log.push(format!(
        "uploaded artifact {sha} ({:.1} MiB)",
        bytes.len() as f64 / 1048576.0
    ));
    Ok(())
}

fn upload_libs(
    t: &RemoteTargetCfg,
    probe: &RemoteProbe,
    tar: &Path,
    hash: &str,
    log: &mut Vec<String>,
) -> Result<(), String> {
    if probe.libs_sha == hash && probe.libs_present {
        log.push(format!("runtime library bundle {hash} already present"));
        return Ok(());
    }
    let bytes = std::fs::read(tar).map_err(|e| format!("read {}: {e}", tar.display()))?;
    let tmp = format!("{}/lib/bundle-{hash}.tar.gz.tmp", probe.root);
    let finaldir = format!("{}/lib/{hash}", probe.root);
    let current = format!("{}/lib/current", probe.root);
    let cmd = format!(
        "mkdir -p {} {} && cat > {} && tar -xzf {} -C {} && ln -sfn {} {}",
        shq(&format!("{}/lib", probe.root)),
        shq(&finaldir),
        shq(&tmp),
        shq(&tmp),
        shq(&finaldir),
        shq(hash),
        shq(&current)
    );
    ssh_cmd(t, &cmd, Some(&bytes), 180).map_err(|e| format!("upload runtime libraries: {e}"))?;
    log.push(format!(
        "uploaded runtime library bundle {hash} ({:.1} MiB compressed)",
        bytes.len() as f64 / 1048576.0
    ));
    Ok(())
}

fn compiler_sha256(cfg: &ServeCfg) -> String {
    let Some(path) = &cfg.tplcc else {
        return String::new();
    };
    match std::fs::read(path) {
        Ok(bytes) => sha256_hex(&bytes),
        Err(_) => String::new(),
    }
}

fn note_remote(
    t: &RemoteTargetCfg,
    root: &str,
    name_q: &str,
    artifact: &str,
    core: &str,
    compiler: &str,
    compiler_sha: &str,
    libs: &str,
    image_in: u32,
    image_out: u32,
) -> Result<(), String> {
    let cmd = format!(
        "note {name_q} {} {} {} {} {} {} {}",
        shq(artifact),
        shq(core),
        shq(compiler),
        shq(libs),
        shq(compiler_sha),
        image_in,
        image_out
    );
    agent(t, Some(root), &cmd, 15).map_err(|e| format!("record remote runtime metadata: {e}"))?;
    Ok(())
}

fn install_remote_service(
    t: &RemoteTargetCfg,
    root: &str,
    name_q: &str,
    log: &mut Vec<String>,
) -> Result<(), String> {
    let out = agent(t, Some(root), &format!("install_service {name_q}"), 25)
        .map_err(|e| format!("install remote service: {e}"))?;
    let text = String::from_utf8_lossy(&out.stdout);
    let supervisor = text
        .lines()
        .find_map(|l| l.strip_prefix("supervisor="))
        .unwrap_or("nohup");
    if supervisor == "systemd-user" {
        log.push("installed systemd --user service (automatic restart; boot start requires user lingering)".into());
    } else {
        log.push("systemd --user unavailable — using a detached nohup process without crash/reboot supervision".into());
    }
    Ok(())
}

fn write_remote_resume(
    t: &RemoteTargetCfg,
    probe: &RemoteProbe,
    freeze_path: &str,
    log: &mut Vec<String>,
) -> Result<(), String> {
    let path = format!("{}/run/{}.resume", probe.root, t.name);
    write_remote(t, &path, freeze_path.as_bytes(), "644", 10)
        .map_err(|e| format!("stage exact-once resume handoff: {e}"))?;
    log.push("staged exact-once resume handoff".into());
    Ok(())
}

pub(crate) fn ctl_ping(sock: &str, timeout_ms: u64) -> bool {
    let Ok(mut c) = Ctl::connect(sock, timeout_ms) else {
        return false;
    };
    c.hello("tplc-remote").is_ok() && c.call_ok(op::PING, &[]).is_ok()
}

fn ctl_freeze(sock: &str, path: &str) -> Result<(), String> {
    let mut c = Ctl::connect(sock, 3000).map_err(|e| format!("connect ctl: {e}"))?;
    c.hello("tplc-remote")
        .map_err(|e| format!("ctl hello: {e}"))?;
    let mut payload = (path.len() as u16).to_le_bytes().to_vec();
    payload.extend_from_slice(path.as_bytes());
    c.call_ok(op::PROG_FREEZE, &payload)
        .map_err(|e| format!("freeze remote program state: {e}"))?;
    Ok(())
}

fn wait_ctl(sock: &str, dur: Duration) -> bool {
    let dl = Instant::now() + dur;
    while Instant::now() < dl {
        if ctl_ping(sock, 500) {
            return true;
        }
        std::thread::sleep(Duration::from_millis(120));
    }
    false
}

fn agent_status_err(e: String) -> String {
    if e.len() > 1600 {
        format!("{}…", &e[..1600])
    } else {
        e
    }
}

/// Compile, install, start, or state-preservingly replace the remote runtime
/// as needed. The ordinary logic package deploy happens afterward through the
/// already transparent ctl tunnel — this op is only the machine/runtime layer.
pub(crate) fn do_remote_deploy(
    cfg: &ServeCfg,
    req: &serde_json::Value,
) -> Result<serde_json::Value, String> {
    let _op = cfg.remote_ops.lock().unwrap();
    let mut files: Vec<(String, Vec<u8>)> = Vec::new();
    if let Some(arr) = req.get("files").and_then(|v| v.as_array()) {
        for f in arr.iter().take(65) {
            let name = sanitize_name(f.get("name").and_then(|v| v.as_str()).unwrap_or(""));
            let content = f.get("content").and_then(|v| v.as_str()).unwrap_or("");
            files.push((name, content.as_bytes().to_vec()));
        }
    }
    if files.is_empty() {
        return Err("remote_deploy needs compile files".into());
    }
    let deploy_map = req
        .get("deployMap")
        .or_else(|| req.get("deploy_map"))
        .and_then(|v| v.as_str())
        .map(str::to_string)
        .filter(|s| !s.trim().is_empty());

    let target = {
        let g = cfg.remote.lock().unwrap();
        match &g.target {
            Some(t) if g.probe.is_some() => t.clone(),
            _ => return Err("no SSH target connected — use remote_connect first".into()),
        }
    };
    let local_ctl = effective_ctl_sock(cfg);
    let local_core = local_runtime_core(cfg)?;
    let core_inputs = local_core.inputs_sha256.clone().unwrap_or_default();
    let compiler_version = env!("CARGO_PKG_VERSION").to_string();
    let compiler_sha = compiler_sha256(cfg);
    let (in_sz, out_sz) = project_image_sizes(cfg);
    let qname = shq(&target.name);
    let mut log: Vec<String> = Vec::new();
    log.push(format!(
        "local runtime-core {} (inputs {}) · tplc {}",
        local_core.fingerprint, core_inputs, compiler_version
    ));

    /* Deployment decisions are only as safe as the probe they are based on.
    A stale probe could make a stopped manually-changed remote look current,
    so refresh failure is fatal here rather than a hidden fallback. */
    let mut probe =
        probe_remote(&target).map_err(|e| format!("refresh remote probe before deploy: {e}"))?;
    let runtime_update = probe.runtime_core != local_core.fingerprint;
    let compiler_update = if compiler_sha.is_empty() {
        probe.tplcc_version != compiler_version
    } else {
        probe.compiler_sha != compiler_sha
    };
    let image_update = probe.pid > 0 && (probe.image_in != in_sz || probe.image_out != out_sz);
    let artifact_missing = probe.artifact_sha.is_empty() || !probe.artifact_present;
    let needs_install = runtime_update || compiler_update || image_update || artifact_missing;
    let mut effective_probe = probe.clone();

    if needs_install {
        if runtime_update {
            log.push(format!(
                "runtime update required: remote core {} → local {}",
                if probe.runtime_core.is_empty() {
                    "(none)"
                } else {
                    &probe.runtime_core
                },
                local_core.fingerprint
            ));
        }
        if compiler_update {
            log.push(format!(
                "compiler update required: remote tplc {} → local {}",
                if probe.tplcc_version.is_empty() {
                    "(none)"
                } else {
                    &probe.tplcc_version
                },
                compiler_version
            ));
        }
        if image_update {
            log.push(format!(
                "process-image size update required: remote {}+{} → local {}+{} bytes",
                probe.image_in, probe.image_out, in_sz, out_sz
            ));
        }
        if artifact_missing {
            log.push("runtime artifact missing remotely — reinstalling".into());
        }

        /* For a stateful process replacement, compile migration metadata
        against the exact bootgen package currently mirrored by the remote
        runtime. No bootgen means the process was never deployed / state has no
        useful predecessor, and a cold initial install is correct. */
        let mut prev_pkg: Option<Vec<u8>> = None;
        if probe.pid > 0 && !probe.bootgen_path.is_empty() {
            let path = probe.bootgen_path.clone();
            match read_remote(&target, &path, 30) {
                Ok(b) if !b.is_empty() => {
                    log.push(format!(
                        "fetched remote boot generation {} bytes for migration analysis",
                        b.len()
                    ));
                    prev_pkg = Some(b);
                }
                Ok(_) => log.push("remote boot generation was empty — cold boot".into()),
                Err(e) => log.push(format!(
                    "could not fetch remote boot generation ({e}) — cold boot"
                )),
            }
        }

        let artifacts = compile_files(
            cfg,
            &files,
            &CompileOptions {
                build: true,
                time: false,
                monolith: true,
                deploy_map: deploy_map.as_deref(),
                change_against: prev_pkg.as_deref(),
            },
        );
        let ok = artifacts
            .envelope
            .get("compile")
            .and_then(|c| c.get("ok"))
            .and_then(|v| v.as_bool())
            .unwrap_or(false);
        if !ok || artifacts.monolith.is_none() {
            return Err(format!(
                "remote monolith compile failed: {}",
                artifacts.envelope
            ));
        }
        let monolith = artifacts.monolith.unwrap();
        let sha = sha256_hex(&monolith);
        log.push(format!("built monolith {sha}"));

        /* Keep an executable local copy for ldd and content-addressed reuse. */
        let cache = remote_cache_dir(cfg).join("artifacts");
        std::fs::create_dir_all(&cache).map_err(|e| format!("mkdir {}: {e}", cache.display()))?;
        let exe_cache = cache.join(format!("{sha}.tplx"));
        if !exe_cache.exists() {
            std::fs::write(&exe_cache, &monolith)
                .map_err(|e| format!("write {}: {e}", exe_cache.display()))?;
            let mut pm = std::fs::metadata(&exe_cache)
                .map_err(|e| e.to_string())?
                .permissions();
            pm.set_mode(0o755);
            let _ = std::fs::set_permissions(&exe_cache, pm);
        }

        let bundle_work = remote_cache_dir(cfg).join(format!("libs-{sha}"));
        let _ = std::fs::remove_dir_all(bundle_work.join("lib"));
        std::fs::create_dir_all(&bundle_work).map_err(|e| format!("mkdir bundle: {e}"))?;
        let (tar, libs_hash) = make_lib_bundle(&exe_cache, &bundle_work)?;
        upload_artifact(&target, &probe, &sha, &monolith, &mut log)?;
        upload_libs(&target, &probe, &tar, &libs_hash, &mut log)?;

        /* Service installation alone does not alter the running process or
        its metadata. Artifact metadata is transactional around the actual
        replacement below: a freeze/stop failure must never mark the new
        runtime current while the old one is still serving. */
        install_remote_service(&target, &probe.root, &qname, &mut log)?;

        let root = probe.root.clone();
        let start_args = format!("start {qname} {} {} {}", shq(&sha), in_sz, out_sz);
        let old_sha = probe.artifact_sha.clone();
        let mut replace_failed: Option<String> = None;
        let mut rollback_status = String::new();

        if probe.pid > 0 {
            /* Freeze through the SSH-forwarded ctl socket, then replace the
            process. The freeze file path is remote-local; the ctl payload only
            carries that string, so tunneling is transparent. */
            ctl_freeze(&local_ctl, &probe.freeze_path)?;
            log.push(format!("froze state → {}", probe.freeze_path));
            /* Keep an immutable rollback copy. The successor is entitled to
            rewrite/consume its own resume file while starting; rollback must
            never depend on bytes the failing successor may have touched. */
            let rollback_freeze = format!("{}.rollback", probe.freeze_path);
            copy_remote(&target, &probe.freeze_path, &rollback_freeze)
                .map_err(|e| format!("preserve rollback freeze snapshot: {e}"))?;
            write_remote_resume(&target, &probe, &probe.freeze_path, &mut log)?;
            /* Only after a durable freeze may the desired runtime identity
            move: once the old process is stopped there is no way back
            except through this handoff, and the systemd unit reads this
            exact row when it execs the successor. */
            note_remote(
                &target,
                &root,
                &qname,
                &sha,
                &local_core.fingerprint,
                &compiler_version,
                &compiler_sha,
                &libs_hash,
                in_sz,
                out_sz,
            )?;
            agent(&target, Some(&root), &format!("stop {qname}"), 25)
                .map_err(|e| format!("stop predecessor after freeze: {}", agent_status_err(e)))?;
            log.push(format!("predecessor pid {} stopped", probe.pid));
            let resume_args = format!("{} {}", start_args, shq(&probe.freeze_path));
            if let Err(e) = agent(&target, Some(&root), &resume_args, 30) {
                replace_failed = Some(format!("start successor: {}", agent_status_err(e)));
            } else if !wait_ctl(&local_ctl, Duration::from_secs(12)) {
                replace_failed = Some("successor did not answer ctl within 12s".into());
            }

            if let Some(err) = replace_failed {
                log.push(format!("runtime update failed: {err} — rolling back"));
                let _ = agent(&target, Some(&root), &format!("stop {qname}"), 20);
                if !old_sha.is_empty() {
                    write_remote_resume(&target, &probe, &rollback_freeze, &mut log).ok();
                    let _ = note_remote(
                        &target,
                        &root,
                        &qname,
                        &old_sha,
                        &probe.runtime_core,
                        &probe.tplcc_version,
                        &probe.compiler_sha,
                        &probe.libs_sha,
                        in_sz,
                        out_sz,
                    );
                    let rb_args = format!(
                        "start {qname} {} {} {} {}",
                        shq(&old_sha),
                        in_sz,
                        out_sz,
                        shq(&rollback_freeze)
                    );
                    match agent(&target, Some(&root), &rb_args, 30) {
                        Ok(_) if wait_ctl(&local_ctl, Duration::from_secs(10)) => {
                            rollback_status = "rollback restored the previous runtime (state rewound to the freeze point)".into();
                            log.push(rollback_status.clone());
                        }
                        Ok(_) => {
                            rollback_status =
                                "rollback process started but ctl did not become healthy".into();
                            log.push(rollback_status.clone());
                        }
                        Err(e2) => {
                            rollback_status = format!("rollback failed: {}", agent_status_err(e2));
                            log.push(rollback_status.clone());
                        }
                    }
                }
                return Err(format!(
                    "remote runtime update failed: {err}; {rollback_status}"
                ));
            }
            remove_remote_file(&target, &rollback_freeze);
            log.push(format!(
                "runtime replaced in place; successor artifact {sha} healthy"
            ));
        } else {
            note_remote(
                &target,
                &root,
                &qname,
                &sha,
                &local_core.fingerprint,
                &compiler_version,
                &compiler_sha,
                &libs_hash,
                in_sz,
                out_sz,
            )?;
            agent(&target, Some(&root), &start_args, 30)
                .map_err(|e| format!("start remote runtime: {}", agent_status_err(e)))?;
            if !wait_ctl(&local_ctl, Duration::from_secs(12)) {
                return Err("remote runtime started but did not answer ctl within 12s — check the remote log shown in target status".into());
            }
            log.push(format!("remote runtime started as artifact {sha}"));
        }

        effective_probe = probe_remote(&target).unwrap_or_else(|_| probe.clone());
    } else if probe.pid == 0 {
        log.push(format!(
            "runtime core {} already current — starting existing artifact",
            probe.runtime_core
        ));
        /* No live process means no freeze/replacement is needed, but the
        systemd launcher reads image sizing from persistent metadata.
        Refresh that row before start or a project image resize would
        apply only to the direct fallback path and be lost on service
        restarts. */
        if probe.image_in != in_sz || probe.image_out != out_sz {
            note_remote(
                &target,
                &probe.root,
                &qname,
                &probe.artifact_sha,
                &probe.runtime_core,
                &probe.tplcc_version,
                &probe.compiler_sha,
                &probe.libs_sha,
                in_sz,
                out_sz,
            )?;
            log.push(format!(
                "updated process-image metadata to {}+{} bytes",
                in_sz, out_sz
            ));
        }
        let args = format!(
            "start {qname} {} {} {}",
            shq(&probe.artifact_sha),
            in_sz,
            out_sz
        );
        install_remote_service(&target, &probe.root, &qname, &mut log)?;
        agent(&target, Some(&probe.root), &args, 30)
            .map_err(|e| format!("start remote runtime: {}", agent_status_err(e)))?;
        if !wait_ctl(&local_ctl, Duration::from_secs(12)) {
            return Err("remote runtime started but did not answer ctl within 12s".into());
        }
        effective_probe = probe_remote(&target).unwrap_or(probe);
    } else {
        log.push(format!(
            "remote runtime core {} already current (pid {})",
            probe.runtime_core, probe.pid
        ));
    }

    {
        let mut g = cfg.remote.lock().unwrap();
        g.probe = Some(effective_probe.clone());
        g.last_error.clear();
    }
    let mut status = remote_status_json(cfg);
    status["deploy"] = serde_json::json!({
        "log": log,
        "runtimeCore": local_core.fingerprint,
        "runtimeCoreInputs": core_inputs,
        "runtimeCoreManifest": local_core.path.display().to_string(),
        "compilerVersion": compiler_version,
        "compilerSha256": compiler_sha,
    });
    Ok(status)
}

pub(crate) fn shutdown_remote(cfg: &ServeCfg) {
    let mut g = cfg.remote.lock().unwrap();
    stop_tunnel(&mut g);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_ldd_collects_absolute_libraries_and_missing() {
        let text = "\
            linux-vdso.so.1 (0x00007fff00000000)\n\
            libssl.so.3 => /lib/x86_64-linux-gnu/libssl.so.3 (0x00007f0000000000)\n\
            libmissing.so.9 => not found\n\
            /lib64/ld-linux-x86-64.so.2 (0x00007f0000100000)\n";
        let (libs, missing) = parse_ldd(text);
        assert!(libs
            .iter()
            .any(|p| p == &PathBuf::from("/lib/x86_64-linux-gnu/libssl.so.3")));
        assert!(libs
            .iter()
            .any(|p| p == &PathBuf::from("/lib64/ld-linux-x86-64.so.2")));
        assert_eq!(missing, vec!["libmissing.so.9"]);
    }

    #[test]
    fn parse_probe_reads_version_supervision_and_image_metadata() {
        let text = "\
agent_version=7\n\
root=/home/plc/.local/share/tplc-remote\n\
uname_machine=x86_64\n\
pid=42\n\
artifact_sha=abc\n\
artifact_present=1\n\
runtime_core=corehash\n\
tplcc_version=0.1.0\n\
compiler_sha=compilersha\n\
libs_sha=libhash\n\
image_in=128\n\
image_out=256\n\
ctl_present=1\n\
systemd_user=1\n\
supervisor=systemd-user\n\
linger=yes\n";
        let p = parse_probe(text).unwrap();
        assert_eq!(p.agent_version, 7);
        assert_eq!(p.pid, 42);
        assert_eq!(p.artifact_sha, "abc");
        assert!(p.artifact_present);
        assert_eq!(p.image_in, 128);
        assert_eq!(p.image_out, 256);
        assert!(p.systemd_user);
        assert_eq!(p.compiler_sha, "compilersha");
        assert_eq!(p.supervisor, "systemd-user");
        assert_eq!(p.linger, "yes");
    }

    #[test]
    fn target_names_are_sanitized_and_destinations_validated() {
        let req = serde_json::json!({
            "destination": "plc@example.org",
            "name": "line 1;rm -rf /",
            "port": 2222,
            "acceptNew": true
        });
        let t = parse_remote_target(&req).unwrap();
        assert_eq!(t.name, "line_1_rm_-rf__");
        assert_eq!(t.destination, "plc@example.org");
        assert_eq!(t.port, Some(2222));
        assert!(t.accept_new);

        assert!(parse_remote_target(&serde_json::json!({"destination":"host;id"})).is_err());
        assert!(
            parse_remote_target(&serde_json::json!({"destination":"-oProxyCommand=x"})).is_err()
        );
        assert!(parse_remote_target(&serde_json::json!({"destination":""})).is_err());
    }

    #[test]
    fn embedded_agent_script_is_valid_posix_shell() {
        let dir = std::env::temp_dir().join(format!("tplc-agent-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("agent.sh");
        std::fs::write(&path, AGENT_SH).unwrap();
        let out = Command::new("sh").arg("-n").arg(&path).output().unwrap();
        assert!(
            out.status.success(),
            "sh -n failed: {}",
            String::from_utf8_lossy(&out.stderr)
        );
        let _ = std::fs::remove_file(path);
        let _ = std::fs::remove_dir(dir);
    }

    #[test]
    fn systemd_unit_supervises_clean_exits_and_uses_unit_rate_limits() {
        assert!(AGENT_SH.contains("Restart=always"));
        assert!(AGENT_SH.contains("[Unit]\nDescription=TetherPLC remote instance $NAME\nAfter=default.target\nStartLimitIntervalSec=60"));
        assert!(!AGENT_SH.contains("[Service]\nType=simple\nExecStart=/bin/sh -c 'exec \"\\$HOME/.local/share/tplc-remote/bin/agent.sh\" run $NAME'\nRestart=always\nRestartSec=1s\nStartLimitIntervalSec"));
    }
}
