use super::*;

/// One ctl frame carrying a TplcCtlError payload (flags bit15).
pub(crate) fn ctl_error_frame(req_type: u16, req: u64, msg: &str) -> Vec<u8> {
    let mut p = Vec::with_capacity(10 + msg.len());
    p.extend_from_slice(&(-1i32).to_le_bytes()); // TPLC_E_IO
    p.extend_from_slice(&0u32.to_le_bytes()); // subcode
    p.extend_from_slice(&(msg.len() as u16).to_le_bytes());
    p.extend_from_slice(msg.as_bytes());
    ctl_frame(req_type, 0x8000, req, &p)
}

/// Connect the ctl backend and wire the UDS→WS reader: hello +
/// subscribe-all, then a thread forwarding every runtime frame
/// (replies and F_EVENT pushes) to the browser as binary ws msgs.
/// `timeout_ms` bounds the socket-connect retry budget.
fn ctl_link(
    sock: &str,
    w: &Arc<Mutex<TcpStream>>,
    timeout_ms: u64,
    rt: &Arc<Mutex<RtSup>>,
) -> Option<UnixStream> {
    let mut uds = uds_connect(sock, timeout_ms)?;
    uds.set_read_timeout(None).ok();
    if !ctl_hello(&mut uds, "tplc-webui") || !ctl_notify_all(&mut uds) {
        return None;
    }
    if let Ok(mut uds_r) = uds.try_clone() {
        uds_r.set_read_timeout(None).ok();
        let w2 = w.clone();
        let rt2 = rt.clone();
        std::thread::spawn(move || {
            let mut hdr = [0u8; 16];
            loop {
                if !read_full(&mut uds_r, &mut hdr) {
                    break;
                }
                let len = u32::from_le_bytes(hdr[4..8].try_into().unwrap()) as usize;
                if len > 8 * 1024 * 1024 {
                    break;
                }
                let mut fr = hdr.to_vec();
                fr.resize(16 + len, 0);
                if len > 0 && !read_full(&mut uds_r, &mut fr[16..]) {
                    break;
                }
                /* a successful PROG_START means a (re)deployed package
                is now live — its DEPLOY_MAP section may differ from
                the map the auto-rt bridge was spawned with.  Flag it;
                the supervisor compares hashes and restarts the
                bridge only on real drift (logic-only redeploys keep
                the same map and don't bounce the program). */
                let mtype = u16::from_le_bytes([fr[0], fr[1]]);
                let flags = u16::from_le_bytes([fr[2], fr[3]]);
                if mtype == op::PROG_START && flags & 0x8000 == 0 {
                    rt2.lock().unwrap().map_dirty = true;
                }
                let mut g = w2.lock().unwrap();
                if !ws_send_frame(&mut *g, 0x2, &fr) {
                    break;
                }
            }
            // ctl went away — drop the ws too so the client reconnects
            let _ = uds_r.shutdown(std::net::Shutdown::Both);
        });
    }
    Some(uds)
}

pub(crate) fn handle_ws(
    mut cfd: TcpStream,
    head: String,
    cfg: &ServeCfg,
    cache: &Arc<Mutex<(String, bool)>>,
) {
    // ctl backend is best-effort: meta-ops (compile/blocks/…) work
    // without a runtime; ctl frames get a synthesized F_ERROR reply.
    // Handshake + meta worker come up FIRST — uds_connect retries a
    // missing ctl socket for up to 2s and must not stall the ws upgrade
    // or the meta-ops that never needed the runtime (iface_list took a
    // 2s+ hit on every connect before this reorder).
    if !ws_handshake(&mut cfd, &head) {
        return;
    }
    cfd.set_read_timeout(None).ok();
    cfd.set_nodelay(true).ok();

    let cfg2 = cfg.clone();
    let cache2 = cache.clone();
    let cfd_w = match cfd.try_clone() {
        Ok(s) => Arc::new(Mutex::new(s)),
        Err(_) => return,
    };
    let (tx, rx) = std::sync::mpsc::channel::<serde_json::Value>();

    // meta-op worker: JSON text requests → JSON text replies
    {
        let w = cfd_w.clone();
        std::thread::spawn(move || {
            while let Ok(req) = rx.recv() {
                let id = req.get("id").cloned().unwrap_or(serde_json::Value::Null);
                let mut rep = meta_dispatch(&cfg2, &cache2, &req);
                rep["id"] = id;
                let text = rep.to_string();
                let mut g = w.lock().unwrap();
                if !ws_send_frame(&mut *g, 0x1, text.as_bytes()) {
                    break;
                }
            }
        });
    }

    /* ctl UDS connects in the background — set OnceLock when the retry
    budget resolves either way. ctl-frame writers wait on it (same
    ≤2s semantics as before); meta-ops and the ws upgrade don't. */
    /* The OnceLock resolves once the initial ≤2s connect budget is
    spent — writers wait on it, then may re-link through the inner
    Mutex when the backend comes up (or dies) later. */
    let uds_slot = Arc::new(std::sync::OnceLock::<Mutex<Option<UnixStream>>>::new());
    {
        let slot = uds_slot.clone();
        let sock = effective_ctl_sock(cfg);
        let w = cfd_w.clone();
        let rt = cfg.rt.clone();
        std::thread::spawn(move || {
            let _ = slot.set(Mutex::new(ctl_link(&sock, &w, 2000, &rt)));
        });
    }

    // WS → UDS (this thread): binary → ctl frame, text → meta channel
    let mut wsmsg: Vec<u8> = Vec::new();
    let mut ws_is_text = false;
    loop {
        let Some((op, payload, fin)) = ws_read_frame(&mut cfd) else {
            break;
        };
        match op {
            0x8 => {
                let _ = ws_send_frame(&mut cfd, 0x8, &payload);
                break;
            }
            0x9 => {
                let _ = ws_send_frame(&mut cfd, 0xA, &payload);
            }
            0xA => {}
            0x0 | 0x1 | 0x2 => {
                if op != 0x0 {
                    wsmsg.clear();
                    ws_is_text = op == 0x1;
                }
                wsmsg.extend_from_slice(&payload);
                if !fin {
                    continue;
                }
                let msg = std::mem::take(&mut wsmsg);
                if ws_is_text {
                    if let Ok(v) = serde_json::from_slice::<serde_json::Value>(&msg) {
                        if tx.send(v).is_err() {
                            break;
                        }
                    }
                } else if msg.len() >= 16 {
                    // wait (bounded by the connect budget) for the ctl
                    // backend — the connect thread sets the slot whether
                    // it landed a stream or exhausted retries.  A None
                    // slot or a dead stream gets ONE quick re-link: the
                    // runtime may have been started after this ws
                    // connected (previously it stayed dead until reload).
                    let mut wrote = false;
                    {
                        let mut g = uds_slot.wait().lock().unwrap();
                        if g.is_none() {
                            *g = ctl_link(&effective_ctl_sock(cfg), &cfd_w, 300, &cfg.rt);
                        }
                        if let Some(u) = g.as_mut() {
                            wrote = u.write_all(&msg).is_ok();
                            if !wrote {
                                *g = None; // dead stream — drop it
                            }
                        }
                    }
                    /* auto-rt: the supervisor may be spawning tether-plc
                    right now — give ctl up to ~12s to appear instead
                    of erroring the first deploy.  Only waits when a
                    package exists to boot (otherwise nothing can
                    come up and the wait is pure latency). */
                    if !wrote
                        && cfg.auto_rt
                        && !remote_active(cfg)
                        && cfg
                            .last_pkg
                            .lock()
                            .unwrap()
                            .as_ref()
                            .is_some_and(|p| !p.is_empty())
                    {
                        let deadline =
                            std::time::Instant::now() + std::time::Duration::from_secs(12);
                        while std::time::Instant::now() < deadline {
                            std::thread::sleep(std::time::Duration::from_millis(300));
                            if let Some(mut u) =
                                ctl_link(&effective_ctl_sock(cfg), &cfd_w, 300, &cfg.rt)
                            {
                                wrote = u.write_all(&msg).is_ok();
                                if wrote {
                                    *uds_slot.wait().lock().unwrap() = Some(u);
                                    break;
                                }
                            }
                        }
                    }
                    if !wrote {
                        // no runtime: parse req id and error the call
                        let t = u16::from_le_bytes([msg[0], msg[1]]);
                        let req = u64::from_le_bytes(msg[8..16].try_into().unwrap());
                        let err =
                            ctl_error_frame(t, req, "ctl backend down — no runtime is running");
                        let mut g = cfd_w.lock().unwrap();
                        if !ws_send_frame(&mut *g, 0x2, &err) {
                            break;
                        }
                    }
                }
            }
            _ => {}
        }
        if STOP.load(Ordering::Relaxed) {
            break;
        }
    }
    if let Some(mu) = uds_slot.get() {
        if let Some(u) = mu.lock().unwrap().take() {
            let _ = u.shutdown(std::net::Shutdown::Both);
        }
    }
}
