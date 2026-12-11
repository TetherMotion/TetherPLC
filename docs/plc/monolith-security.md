# Monolithic Runtime — Security Posture Re-signoff

This is the re-signoff required by the acceptance matrix for moving
protocol engines in-process. It restates the threat model, honestly
assesses what the sandbox still buys when network sockets must be
allowed inside the scan process, and names the compensating controls
that carry the weight the seccomp network denial used to carry.

## 1. What changed

Legacy dynamic mode:

```
tether-plc (scan process, seccomp: socket() = AF_UNIX only)
  ├─ generated program code + service shims
  └─ framed UDS control channels ──> tplc-netd / tplc-mqttd / …
                                      (separate processes, unrestricted)
```

The scan process was **network-incapable by construction**: even
attacker-controlled generated code could not open a network socket,
because seccomp killed the process on any non-UDS `socket()`.

Monolithic mode — which is now the universal runtime shape, not a
`.tplx`-only special case; `tether-plc` runs engines in-process in
every mode:

```
tether-plc / machine.tplx (one process, engines are threads inside it)
  ├─ generated program code + service shims
  ├─ netd/mqttd/modbusd/sockd/uaad engine threads
  └─ cyclic EtherCAT pumps
```

The process necessarily creates AF_INET/AF_INET6/AF_NETLINK/AF_PACKET
sockets. seccomp filters syscall *numbers* and argument *values*, not
*intent* — it cannot distinguish a curl socket opened by the netd
engine thread from a socket opened by exploited generated code.
**In-process network containment is therefore not a claim this
architecture can make, and this document does not make it.**

## 2. Threat model restatement

Adversaries considered:

1. **Malicious or vulnerable application package** — an ST program or
   library that behaves hostilely (by supply chain or by exploit of a
   compiler/runtime bug). The package is the unit of trust.
2. **Network attacker** — hostile peers on the protocols the PLC
   speaks (broker, OPC UA clients, EtherCAT segments).
3. **Local unprivileged attacker** — another user on the deployment
   host probing the ctl channel or the process image.

Not in scope: a root-equivalent attacker on the host (nothing in
process scope can help), physical/fieldbus-layer attackers without a
software path (covered by the safety docs).

## 3. What the in-process sandbox still enforces

`installSandboxMonolith()` keeps, under seccomp where available:

- **no `execve`** — clone/fork are whitelisted for threads, but exec
  is not: the process cannot re-purpose itself or spawn helpers.
  Combined with `PR_SET_NO_NEW_PRIVS`, privilege escalation via
  setuid/file-capabilities is closed.
- **no ptrace/mount/module-loading syscall classes** — the process
  cannot inspect or alter other processes or the system.
- **rlimits** — NOFILE 256, FSIZE 64 MiB, MEMLOCK 0, CORE 0: bounded
  resource exhaustion and no core-dump leakage of process memory
  (retain contents, credentials handed to FBs).
- **socket families restricted to the needed set** — AF_UNIX,
  AF_INET, AF_INET6, AF_NETLINK, AF_PACKET; no AF_BLUETOOTH/AF_RDS/
  exotic families.

Verification status: the profile is **exercised at rlimits level on
this development machine** (no libseccomp dev headers — the build
degrades gracefully and logs so). The monolith test suite
(`tests/monolith/`) runs **without `--no-sandbox`**, so every green
run proves the sandboxed posture boots, scans, networks, freezes and
resumes. On libseccomp-equipped deployments the full profile applies;
validating engine syscall coverage there is an open verification
item (worst case the process dies loudly at engine start — fail-safe,
not silent bypass).

## 4. What no longer holds — and the compensating controls

**Lost:** generated code in a compromised package can open network
sockets (subject to the same syscalls the engines use). The scan
process is no longer network-incapable by construction.

Weight shifts to these controls, in order of importance:

1. **Artifact authenticity is the primary trust boundary.**
   `signature.policy=require-trusted` with a deployment trust root
   means only signed packages/monoliths load at all (see
   `crypto-auth.md`). In the monolith model the artifact is a single
   executable — exactly one artifact to sign, transfer, and verify,
   which is *simpler* to control than the legacy package+runtime pair.
   The update path authenticates channels independently
   (`--update-auth`, `update_auth` test).
2. **Deployment-level network containment replaces in-process
   containment.** The monolith's legitimate network behavior is known
   per application: which broker, which OPC UA port, which EtherCAT
   interface. That is exactly what egress firewalls and systemd units
   express better than seccomp ever could:
   ```
   # systemd unit hardening for a monolith service
   NoNewPrivileges=yes
   PrivateTmp=yes
   ProtectSystem=strict
   ProtectHome=yes
   # egress restricted to the legitimately used endpoints:
   IPAddressAllow=127.0.0.1/32 192.168.4.0/24
   IPAddressDeny=any
   ```
   Socket-family filtering at this level (`RestrictAddressFamilies`)
   is not useful for monoliths — they legitimately need the families
   seccomp already whitelists — but per-destination filtering is both
   possible and more precise than anything in-process.
3. **The type system is unchanged.** IEC 61131-3 generated code has no
   pointer arithmetic, no eval, no dynamic loading. The exploit path
   to "generated code opens unexpected sockets" already requires a
   memory-corruption primitive in the runtime itself — the sandbox
   never was the first line against that, the language is.
4. **The ctl channel keeps its authz model** — peer-cred roles,
   rate-limited mutating ops, signed-update enforcement. Nothing about
   the monolith changes the management surface.

## 5. Residual risks accepted

- A runtime memory-corruption exploit has network access in-process.
  Mitigations are compiler hardening (ASLR/stack canaries/RELRO as
  the runtime-core link emits them — verify per toolchain) and the
  controls above.
- UDP/raw EtherCAT in-process means AF_PACKET with ioctl — broad
  syscall surface, unavoidable for a master stack; bounded by the
  family whitelist and deployment containment.
- seccomp profile verification on libseccomp hosts is open (§3).

## 6. Verdict

Re-signed off: the monolithic model trades in-process network
containment — which the legacy split-process design could enforce —
for a single-artifact trust model that is simpler to sign, verify,
deploy and roll back. The trade is acceptable because (a) the primary
trust boundary was always artifact authenticity, not the sandbox,
(b) network containment moves to the deployment layer where it is
strictly more expressive, and (c) the sandbox retains every control
that does not depend on distinguishing engine from program sockets.
