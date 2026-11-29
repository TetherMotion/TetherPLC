//! mqtt_probe — live MQTT broker check for the IDE.
//!
//! The WebUI's HA/connection pane calls the `mqtt_probe` meta-op with
//! the configured broker endpoint; we open a real transport
//! (tcp/ssl/ws/wss) and run a full MQTT CONNECT → CONNACK exchange,
//! so reachability AND credentials are verified — not just TCP.
//!
//! TLS transports go through `openssl s_client` (same shell-out
//! pattern `ha.rs` uses for https URLs): the crate deliberately
//! stays free of TLS/async deps for cross-build friendliness.

use serde_json::{json, Value};
use std::io::{ErrorKind, Read, Write};
use std::net::{TcpStream, ToSocketAddrs};
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};
use std::sync::mpsc;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use crate::ha::parse_mqtt_url;

/* ------------------------------------------------------------------ */
/* request → resolved probe parameters                                  */
/* ------------------------------------------------------------------ */

#[derive(Clone)]
struct Probe {
    /// connect target without any /path suffix (may be "[v6]").
    connect_host: String,
    /// websocket upgrade path incl. query ("" = Paho default /mqtt).
    ws_path: String,
    port: u16,
    /// resolved transport: 1 tcp, 2 ssl, 3 ws, 4 wss (auto already
    /// mapped the way MqttService does: use_tls ? ssl : tcp).
    transport: u8,
    tls: bool,
    ws: bool,
    insecure: bool,
    ca: String,
    cert: String,
    key: String,
    user: String,
    pass: String,
    /// MQTT protocol level: 3 = 3.1.1, 5 = v5.
    version: u8,
    timeout: Duration,
}

/// `mqtt_probe` meta-op entry point.  Always resolves to a JSON
/// object — `{connected, detail, transport, tls, mqtt_version,
/// elapsed_ms}` — so the UI can render broker refusals (bad
/// credentials, ACLs) distinctly from transport failures.  Only a
/// malformed request is an error.
pub fn probe_json(req: &Value) -> Result<Value, String> {
    let get = |k: &str| {
        req.get(k)
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .trim()
            .to_string()
    };
    let url = get("url");
    let (host, port, transport, use_tls, iuser, ipass) = if !url.is_empty() {
        let p = parse_mqtt_url(&url)?;
        (
            p.host,
            u64::from(p.port),
            u64::from(p.transport),
            p.use_tls,
            p.user,
            p.pass,
        )
    } else {
        let h = get("host");
        if h.is_empty() {
            return Err("mqtt_probe needs `url` or `host`".into());
        }
        (
            h,
            req.get("port").and_then(|v| v.as_u64()).unwrap_or(0),
            req.get("transport").and_then(|v| v.as_u64()).unwrap_or(0),
            req.get("use_tls")
                .and_then(|v| v.as_bool())
                .unwrap_or(false),
            String::new(),
            String::new(),
        )
    };
    // explicit credential fields win; url-embedded user:pass@ is the
    // fallback (the IDE keeps them in sync anyway).
    let user = {
        let u = get("user");
        if u.is_empty() {
            iuser
        } else {
            u
        }
    };
    let pass = {
        let p = get("pass");
        if p.is_empty() {
            ipass
        } else {
            p
        }
    };
    // transport 0 = auto — mirror MqttService: use_tls ? ssl : tcp.
    let transport = if transport == 0 {
        if use_tls {
            2
        } else {
            1
        }
    } else {
        transport
    };
    let (tls, ws, tname) = match transport {
        1 => (false, false, "tcp"),
        2 => (true, false, "ssl"),
        3 => (false, true, "ws"),
        4 => (true, true, "wss"),
        _ => return Err(format!("unsupported MQTT transport {transport}")),
    };
    let port = if port == 0 {
        match transport {
            1 => 1883,
            2 => 8883,
            3 => 80,
            _ => 443,
        }
    } else {
        port
    };
    if port > 65535 {
        return Err("MQTT port out of range".into());
    }
    // ws/wss hosts may carry a '/'-suffixed path (+query) — split it
    // off for the TCP/TLS connect and keep it for the upgrade.
    let (connect_host, ws_path) = if ws {
        match host.find('/') {
            Some(i) => (host[..i].to_string(), host[i..].to_string()),
            None => (host.clone(), String::new()),
        }
    } else {
        (host.clone(), String::new())
    };
    if connect_host.is_empty() {
        return Err("MQTT URL has no host".into());
    }
    let version = match req.get("mqtt_ver").and_then(|v| v.as_u64()).unwrap_or(5) {
        3 => 3u8,
        _ => 5u8,
    };
    let timeout_ms = req
        .get("timeout_ms")
        .and_then(|v| v.as_u64())
        .unwrap_or(8000)
        .clamp(1000, 30000);
    let p = Probe {
        connect_host,
        ws_path,
        port: port as u16,
        transport: transport as u8,
        tls,
        ws,
        insecure: req
            .get("insecure")
            .and_then(|v| v.as_bool())
            .unwrap_or(false),
        ca: get("ca"),
        cert: get("cert"),
        key: get("key"),
        user,
        pass,
        version,
        timeout: Duration::from_millis(timeout_ms),
    };

    /* The probe runs on its own thread: TLS goes through a child
    `openssl s_client` whose pipes have no read timeout, so the
    outer channel deadline is the only bound — on expiry we kill
    the child, which fails the blocked read and lets the thread
    exit. */
    let t0 = Instant::now();
    let slot = Arc::new(Mutex::new(None::<Child>));
    let (tx, rx) = mpsc::channel();
    {
        let p = p.clone();
        let slot = slot.clone();
        thread::spawn(move || {
            let _ = tx.send(run(&p, &slot));
        });
    }
    let deadline = p.timeout + Duration::from_secs(4);
    let (connected, detail) = match rx.recv_timeout(deadline) {
        Ok(r) => r,
        Err(_) => {
            if let Some(mut c) = slot.lock().unwrap().take() {
                let _ = c.kill();
            }
            (false, "probe timed out".to_string())
        }
    };
    Ok(json!({
        "connected": connected,
        "detail": detail,
        "transport": tname,
        "tls": tls,
        "mqtt_version": p.version,
        "elapsed_ms": t0.elapsed().as_millis() as u64,
    }))
}

/* ------------------------------------------------------------------ */
/* transport                                                           */
/* ------------------------------------------------------------------ */

trait ProbeIo {
    fn send_all(&mut self, b: &[u8]) -> Result<(), String>;
    fn recv_exact(&mut self, b: &mut [u8]) -> Result<(), String>;
}

fn io_err(e: &std::io::Error) -> String {
    match e.kind() {
        ErrorKind::TimedOut | ErrorKind::WouldBlock => "timeout".to_string(),
        ErrorKind::UnexpectedEof => "connection closed by peer".to_string(),
        _ => e.to_string(),
    }
}

impl ProbeIo for TcpStream {
    fn send_all(&mut self, b: &[u8]) -> Result<(), String> {
        Write::write_all(self, b).map_err(|e| io_err(&e))
    }
    fn recv_exact(&mut self, b: &mut [u8]) -> Result<(), String> {
        Read::read_exact(self, b).map_err(|e| io_err(&e))
    }
}

fn tcp_connect(p: &Probe) -> Result<TcpStream, String> {
    // bracket bare IPv6 literals for ToSocketAddrs / Host header use
    let hp = if p.connect_host.contains(':') && !p.connect_host.starts_with('[') {
        format!("[{}]", p.connect_host)
    } else {
        p.connect_host.clone()
    };
    let addrs: Vec<_> = (hp.as_str(), p.port)
        .to_socket_addrs()
        .map_err(|e| format!("resolve {hp}:{}: {e}", p.port))?
        .collect();
    let mut last = String::new();
    for a in addrs {
        match TcpStream::connect_timeout(&a, p.timeout.min(Duration::from_secs(5))) {
            Ok(s) => {
                s.set_read_timeout(Some(p.timeout)).ok();
                s.set_write_timeout(Some(p.timeout)).ok();
                s.set_nodelay(true).ok();
                return Ok(s);
            }
            Err(e) => last = e.to_string(),
        }
    }
    Err(format!("connect {hp}:{}: {last}", p.port))
}

/// TLS via `openssl s_client` — stdin/stdout form a raw TLS pipe.
/// The Child stays in `slot` so the outer deadline can kill it.
struct TlsIo {
    inp: ChildStdin,
    out: ChildStdout,
    slot: Arc<Mutex<Option<Child>>>,
}

impl Drop for TlsIo {
    fn drop(&mut self) {
        if let Some(mut c) = self.slot.lock().unwrap().take() {
            let _ = c.kill();
            let _ = c.wait();
        }
    }
}

impl ProbeIo for TlsIo {
    fn send_all(&mut self, b: &[u8]) -> Result<(), String> {
        self.inp.write_all(b).map_err(|e| io_err(&e))
    }
    fn recv_exact(&mut self, b: &mut [u8]) -> Result<(), String> {
        self.out.read_exact(b).map_err(|e| io_err(&e))
    }
}

fn tls_connect(p: &Probe, slot: &Arc<Mutex<Option<Child>>>) -> Result<TlsIo, String> {
    let sni = p
        .connect_host
        .trim_start_matches('[')
        .trim_end_matches(']')
        .to_string();
    let mut cmd = Command::new("openssl");
    cmd.arg("s_client")
        .arg("-connect")
        .arg(format!("{}:{}", p.connect_host, p.port))
        .arg("-servername")
        .arg(&sni)
        .arg("-quiet");
    /* s_client verifies against the system store but only aborts on
    -verify_return_error; without it verification failures are
    warnings — exactly the insecure toggle semantics. */
    if !p.insecure {
        cmd.arg("-verify_return_error");
    }
    if !p.ca.is_empty() {
        cmd.arg("-CAfile").arg(&p.ca);
    }
    if !p.cert.is_empty() {
        cmd.arg("-cert").arg(&p.cert);
    }
    if !p.key.is_empty() {
        cmd.arg("-key").arg(&p.key);
    }
    cmd.stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::null());
    let mut child = cmd
        .spawn()
        .map_err(|e| format!("TLS probe needs `openssl s_client` on PATH: {e}"))?;
    let inp = child.stdin.take().ok_or("openssl stdin unavailable")?;
    let out = child.stdout.take().ok_or("openssl stdout unavailable")?;
    *slot.lock().unwrap() = Some(child);
    Ok(TlsIo {
        inp,
        out,
        slot: slot.clone(),
    })
}

/* ------------------------------------------------------------------ */
/* websocket transport (ws/wss)                                        */
/* ------------------------------------------------------------------ */

fn b64(data: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(data.len().div_ceil(3) * 4);
    for c in data.chunks(3) {
        let n = ((c[0] as u32) << 16)
            | ((*c.get(1).unwrap_or(&0) as u32) << 8)
            | (*c.get(2).unwrap_or(&0) as u32);
        out.push(T[(n >> 18) as usize & 63] as char);
        out.push(T[(n >> 12) as usize & 63] as char);
        out.push(if c.len() > 1 {
            T[(n >> 6) as usize & 63] as char
        } else {
            '='
        });
        out.push(if c.len() > 2 {
            T[n as usize & 63] as char
        } else {
            '='
        });
    }
    out
}

fn ws_handshake(io: &mut dyn ProbeIo, p: &Probe) -> Result<(), String> {
    let path = if p.ws_path.is_empty() {
        "/mqtt"
    } else {
        p.ws_path.as_str()
    };
    /* Sec-WebSocket-Key just needs 16 bytes of entropy base64'd —
    xorshift over time+pid is plenty (the server echoes it). */
    let mut x = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos() as u64)
        .unwrap_or(0)
        ^ (std::process::id() as u64).wrapping_mul(0x9e3779b97f4a7c15);
    let mut raw = [0u8; 16];
    for b in raw.iter_mut() {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        *b = x as u8;
    }
    let hosthdr = if (p.transport == 3 && p.port == 80) || (p.transport == 4 && p.port == 443) {
        p.connect_host.clone()
    } else {
        format!("{}:{}", p.connect_host, p.port)
    };
    let req = format!(
        "GET {path} HTTP/1.1\r\nHost: {hosthdr}\r\nUpgrade: websocket\r\n\
         Connection: Upgrade\r\nSec-WebSocket-Key: {}\r\n\
         Sec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: mqtt\r\n\r\n",
        b64(&raw)
    );
    io.send_all(req.as_bytes())
        .map_err(|e| format!("websocket upgrade send: {e}"))?;
    let mut resp = Vec::with_capacity(1024);
    loop {
        let mut b = [0u8; 1];
        io.recv_exact(&mut b)
            .map_err(|e| format!("websocket upgrade response: {e}"))?;
        resp.push(b[0]);
        if resp.ends_with(b"\r\n\r\n") {
            break;
        }
        if resp.len() > 16384 {
            return Err("websocket upgrade response too large".into());
        }
    }
    let text = String::from_utf8_lossy(&resp);
    let status = text.lines().next().unwrap_or("").trim();
    if !status.contains("101") {
        return Err(format!("websocket upgrade rejected: {status}"));
    }
    Ok(())
}

/// WebSocket framing over any byte-stream ProbeIo.  Server→client
/// frames are reassembled into a plain byte stream (pings answered,
/// close reported); client→server sends one masked binary frame per
/// send_all call — MQTT CONNECT fits in a single call.
struct WsIo {
    inner: Box<dyn ProbeIo>,
    rx: Vec<u8>,
    rx_pos: usize,
    ctr: u32,
}

impl WsIo {
    fn new(inner: Box<dyn ProbeIo>) -> Self {
        Self {
            inner,
            rx: Vec::new(),
            rx_pos: 0,
            ctr: 0,
        }
    }

    fn send_frame(&mut self, op: u8, payload: &[u8]) -> Result<(), String> {
        self.ctr = self.ctr.wrapping_add(0x9e3779b9);
        let key = self.ctr.to_be_bytes();
        let n = payload.len();
        let mut hdr = vec![0x80 | op];
        if n < 126 {
            hdr.push(0x80 | n as u8);
        } else if n <= 0xffff {
            hdr.push(0x80 | 126);
            hdr.extend_from_slice(&(n as u16).to_be_bytes());
        } else {
            hdr.push(0x80 | 127);
            hdr.extend_from_slice(&(n as u64).to_be_bytes());
        }
        self.inner.send_all(&hdr)?;
        self.inner.send_all(&key)?;
        let masked: Vec<u8> = payload
            .iter()
            .enumerate()
            .map(|(i, b)| b ^ key[i % 4])
            .collect();
        self.inner.send_all(&masked)
    }

    /// read one server frame; data opcodes append to self.rx,
    /// control frames are handled inline.
    fn read_frame(&mut self) -> Result<(), String> {
        let mut h = [0u8; 2];
        self.inner.recv_exact(&mut h)?;
        let op = h[0] & 0x0f;
        let masked = h[1] & 0x80 != 0;
        let mut len = (h[1] & 0x7f) as u64;
        if len == 126 {
            let mut b = [0u8; 2];
            self.inner.recv_exact(&mut b)?;
            len = u16::from_be_bytes(b) as u64;
        } else if len == 127 {
            let mut b = [0u8; 8];
            self.inner.recv_exact(&mut b)?;
            len = u64::from_be_bytes(b);
        }
        if len > (1 << 22) {
            return Err("websocket frame too large".into());
        }
        let mut mask = [0u8; 4];
        if masked {
            self.inner.recv_exact(&mut mask)?;
        }
        let mut pay = vec![0u8; len as usize];
        if len > 0 {
            self.inner.recv_exact(&mut pay)?;
        }
        if masked {
            for (i, b) in pay.iter_mut().enumerate() {
                *b ^= mask[i % 4];
            }
        }
        match op {
            0x8 => Err("broker closed the websocket".into()),
            0x9 => self.send_frame(0xA, &pay),
            0x1 | 0x2 | 0x0 => {
                self.rx.extend_from_slice(&pay);
                Ok(())
            }
            _ => Ok(()),
        }
    }
}

impl ProbeIo for WsIo {
    fn send_all(&mut self, b: &[u8]) -> Result<(), String> {
        self.send_frame(0x2, b)
            .map_err(|e| format!("websocket send: {e}"))
    }
    fn recv_exact(&mut self, b: &mut [u8]) -> Result<(), String> {
        let mut got = 0;
        while got < b.len() {
            if self.rx_pos < self.rx.len() {
                let n = (b.len() - got).min(self.rx.len() - self.rx_pos);
                b[got..got + n].copy_from_slice(&self.rx[self.rx_pos..self.rx_pos + n]);
                self.rx_pos += n;
                got += n;
            } else {
                self.rx.clear();
                self.rx_pos = 0;
                self.read_frame()?;
            }
        }
        Ok(())
    }
}

/* ------------------------------------------------------------------ */
/* MQTT CONNECT → CONNACK                                              */
/* ------------------------------------------------------------------ */

fn put_utf8(out: &mut Vec<u8>, s: &str) {
    let b = s.as_bytes();
    out.extend_from_slice(&(b.len() as u16).to_be_bytes());
    out.extend_from_slice(b);
}

fn connect_packet(p: &Probe) -> Vec<u8> {
    // ≤23 chars keeps MQTT 3.1.1 brokers happy; pid disambiguates.
    let cid = format!("tplcprobe{}", std::process::id());
    let mut vh = Vec::with_capacity(16);
    vh.extend_from_slice(&[0, 4]);
    vh.extend_from_slice(b"MQTT");
    vh.push(p.version);
    let mut flags = 0x02u8; // clean start (v5) / clean session (v3)
    if !p.user.is_empty() {
        flags |= 0x80;
    }
    // v3.1.1 forbids the password flag without the username flag.
    if !p.pass.is_empty() && (p.version == 5 || !p.user.is_empty()) {
        flags |= 0x40;
    }
    vh.push(flags);
    vh.extend_from_slice(&30u16.to_be_bytes()); // keepalive
    if p.version == 5 {
        vh.push(0); // connect properties: empty
    }
    let mut pay = Vec::new();
    put_utf8(&mut pay, &cid);
    if flags & 0x80 != 0 {
        put_utf8(&mut pay, &p.user);
    }
    if flags & 0x40 != 0 {
        put_utf8(&mut pay, &p.pass);
    }
    let mut pkt = Vec::with_capacity(2 + vh.len() + pay.len());
    pkt.push(0x10);
    let mut n = vh.len() + pay.len();
    loop {
        let mut d = (n % 128) as u8;
        n /= 128;
        if n > 0 {
            d |= 0x80;
        }
        pkt.push(d);
        if n == 0 {
            break;
        }
    }
    pkt.extend_from_slice(&vh);
    pkt.extend_from_slice(&pay);
    pkt
}

fn connack_reason(version: u8, rc: u8) -> String {
    let v5 = version == 5;
    let s = match rc {
        0 => "success",
        1 if v5 => "unspecified error",
        1 => "unacceptable protocol version",
        2 if v5 => "malformed packet",
        2 => "identifier rejected",
        3 if v5 => "protocol error",
        3 => "server unavailable",
        4 if v5 => "unsupported protocol version",
        4 => "bad user name or password",
        5 if v5 => "client identifier not valid",
        5 => "not authorized",
        0x80 => "unspecified error",
        0x83 => "implementation specific error",
        0x84 => "unsupported protocol version",
        0x85 => "client identifier not valid",
        0x86 => "bad user name or password",
        0x87 => "not authorized",
        0x88 => "server moved",
        0x89 => "server unavailable",
        0x8a => "server busy",
        0x8c => "bad authentication method",
        0x90 => "topic name invalid",
        0x95 => "packet too large",
        0x97 => "quota exceeded",
        0x99 => "payload format invalid",
        0x9a => "retain not supported",
        0x9b => "QoS not supported",
        0x9c => "use another server",
        0x9d => "server moved",
        0x9f => "connection rate exceeded",
        _ => "connection refused",
    };
    format!("CONNACK rc={rc} ({s})")
}

fn mqtt_exchange(io: &mut dyn ProbeIo, p: &Probe) -> Result<(bool, String), String> {
    let pkt = connect_packet(p);
    io.send_all(&pkt)
        .map_err(|e| format!("send CONNECT: {e}"))?;
    let mut h = [0u8; 2];
    io.recv_exact(&mut h)
        .map_err(|e| format!("waiting for CONNACK: {e}"))?;
    if h[0] != 0x20 {
        return Ok((
            false,
            format!("expected CONNACK, got packet 0x{:02x}", h[0]),
        ));
    }
    // remaining length (varint) — h[1] is its first byte
    let mut rem = 0u32;
    let mut mul = 1u32;
    let mut b = h[1];
    loop {
        rem += u32::from(b & 0x7f) * mul;
        if b & 0x80 == 0 {
            break;
        }
        mul = mul.saturating_mul(128);
        if mul > (1 << 21) {
            return Ok((false, "CONNACK length overflow".into()));
        }
        let mut one = [0u8; 1];
        io.recv_exact(&mut one)
            .map_err(|e| format!("CONNACK length: {e}"))?;
        b = one[0];
    }
    let mut body = vec![0u8; rem as usize];
    if rem > 0 {
        io.recv_exact(&mut body)
            .map_err(|e| format!("CONNACK body: {e}"))?;
    }
    if body.len() < 2 {
        return Ok((false, "short CONNACK".into()));
    }
    let rc = body[1];
    if rc == 0 {
        // polite disconnect — best effort, the socket closes anyway
        let _ = io.send_all(&[0xE0, 0x00]);
        Ok((true, "connected".to_string()))
    } else {
        Ok((false, connack_reason(p.version, rc)))
    }
}

/* ------------------------------------------------------------------ */
/* top level                                                            */
/* ------------------------------------------------------------------ */

fn run(p: &Probe, slot: &Arc<Mutex<Option<Child>>>) -> (bool, String) {
    let mut io: Box<dyn ProbeIo> = if p.tls {
        match tls_connect(p, slot) {
            Ok(t) => Box::new(t),
            Err(e) => return (false, e),
        }
    } else {
        match tcp_connect(p) {
            Ok(s) => Box::new(s),
            Err(e) => return (false, e),
        }
    };
    if p.ws {
        if let Err(e) = ws_handshake(&mut *io, p) {
            return (false, e);
        }
        io = Box::new(WsIo::new(io));
    }
    match mqtt_exchange(&mut *io, p) {
        Ok(r) => r,
        Err(e) => (false, e),
    }
}
