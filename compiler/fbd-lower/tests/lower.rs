//! fbd-lower tests — the doc 06 §8 example end-to-end through the
//! mir interpreter, plus validation-code fixtures.

use fbd_lower::{codes, lower, LowerOutput};
use fbd_model::*;
use tplc_mir::interp::program_ctx;
use tplc_mir::interp::{Rt, Value};
use tplc_mir::ir::{Body, StmtKind};
use tplc_mir::layout::layout_program;

fn var_block(id: u64, role: VarRole, name: &str, at: Option<&str>, x: u32, y: u32) -> Block {
    Block {
        id,
        kind: BlockKind::Variable,
        type_ref: String::new(),
        instance: None,
        pos: Pos { x, y },
        params: Default::default(),
        pins: vec![],
        exec_order: 0,
        negated: vec![],
        comment: String::new(),
        bg_color: None,
        role: Some(role),
        flow: None,
        name: Some(name.into()),
        at: at.map(|s| s.into()),
        endpoint: None,
    }
}

fn neg_op_block(id: u64, op: &str, negated: &[u32], x: u32, y: u32) -> Block {
    let mut b = op_block(id, op, x, y);
    b.negated = negated.to_vec();
    b
}

fn op_block(id: u64, op: &str, x: u32, y: u32) -> Block {
    Block {
        id,
        kind: BlockKind::Operator,
        type_ref: op.into(),
        instance: None,
        pos: Pos { x, y },
        params: Default::default(),
        pins: vec![],
        exec_order: 0,
        negated: vec![],
        comment: String::new(),
        bg_color: None,
        role: None,
        flow: None,
        name: None,
        at: None,
        endpoint: None,
    }
}

fn fb_block(id: u64, ty: &str, inst: &str, params: &[(&str, &str)], x: u32, y: u32) -> Block {
    Block {
        id,
        kind: BlockKind::Fb,
        type_ref: ty.into(),
        instance: Some(inst.into()),
        pos: Pos { x, y },
        params: params
            .iter()
            .map(|(k, v)| (k.to_string(), v.to_string()))
            .collect(),
        pins: vec![],
        exec_order: 0,
        negated: vec![],
        comment: String::new(),
        bg_color: None,
        role: None,
        flow: None,
        name: None,
        at: None,
        endpoint: None,
    }
}

fn wire(id: u64, src: (u64, PortSel), dsts: &[(u64, PortSel)], probe: bool) -> Wire {
    Wire {
        id,
        src: PortRef {
            block: src.0,
            port: src.1,
        },
        dsts: dsts
            .iter()
            .map(|(b, p)| PortRef {
                block: *b,
                port: p.clone(),
            })
            .collect(),
        probe,
    }
}

/// doc 06 §8: `%IX0.0 → TON(PT:=200ms).Q → AND(AND NOT %IX0.1) → %QX0.0`
fn debounce_project() -> FbdProject {
    FbdProject {
        schema: SCHEMA_ID.into(),
        project: "deb".into(),
        data_types: vec![],
        global_vars: vec![],
        pous: vec![Pou {
            id: "p1".into(),
            name: "DEB".into(),
            kind: PouKind::Program,
            ret_ty: None,
            en_eno: "relaxed".into(),
            interface: vec![],
            networks: vec![Network {
                id: "n1".into(),
                kind: NetworkKind::Fbd,
                label: String::new(),
                comments: vec![],
                assocs: vec![],
                labels: vec![],
                jumps: vec![],
                returns: vec![],
                blocks: vec![
                    var_block(13, VarRole::In, "StartBtn", Some("%IX0.0"), 1, 4),
                    fb_block(12, "TON", "T_Start", &[("PT", "T#200ms")], 8, 4),
                    var_block(99, VarRole::In, "StopBtn", Some("%IX0.1"), 1, 8),
                    neg_op_block(14, "AND", &[1], 20, 6),
                    var_block(15, VarRole::Out, "MotorRun", Some("%QX0.0"), 30, 6),
                ],
                wires: vec![
                    wire(
                        40,
                        (13, PortSel::Index(0)),
                        &[(12, PortSel::Index(0))],
                        false,
                    ),
                    wire(
                        41,
                        (12, PortSel::Name("Q".into())),
                        &[(14, PortSel::Index(0))],
                        true,
                    ),
                    wire(
                        42,
                        (99, PortSel::Index(0)),
                        &[(14, PortSel::Index(1))],
                        false,
                    ),
                    wire(
                        43,
                        (14, PortSel::Index(0)),
                        &[(15, PortSel::Index(0))],
                        false,
                    ),
                ],
            }],
        }],
        tasks: vec![Task {
            name: "MAIN".into(),
            period_ns: 10_000_000,
            priority: 0,
            programs: vec!["p1".into()],
            kind: "cyclic".into(),
            trigger: None,
        }],
    }
}

fn errors(out: &LowerOutput) -> Vec<&Diag> {
    out.diags
        .iter()
        .filter(|d| d.severity == tplc_mir::diag::Severity::Error)
        .collect()
}

use tplc_mir::diag::Diag;

#[test]
fn debounce_lowers_and_runs() {
    let out = lower(&debounce_project());
    assert!(errors(&out).is_empty(), "{:?}", out.diags);

    let pou = &out.module.pous[0];
    // named located vars + FB instance + probe field
    let names: Vec<&str> = pou.iface.iter().map(|v| v.name.as_str()).collect();
    assert!(names.contains(&"StartBtn"), "{names:?}");
    assert!(names.contains(&"StopBtn"), "{names:?}");
    assert!(names.contains(&"MotorRun"), "{names:?}");
    assert!(names.contains(&"T_Start"), "{names:?}");
    assert!(names.iter().any(|n| n.starts_with("__probe_")), "{names:?}");
    // io bindings for all three located vars
    assert_eq!(out.io_bindings.len(), 3, "{:?}", out.io_bindings);

    // stmt shape: [Call T_Start] [probe store] [Assign MotorRun]
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    assert!(matches!(stmts[0].kind, StmtKind::Call { .. }), "{stmts:?}");
    let last = stmts.last().unwrap();
    assert!(matches!(last.kind, StmtKind::Assign { .. }), "{stmts:?}");

    // run it: press start 200ms → Q up, motor on; release → off
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    let start_field = "StartBtn";
    let run = |rt: &mut Rt, t: u64| {
        rt.now_ns = t;
        rt.exec_all(&ctx, stmts);
    };
    rt.write_field(start_field, &Value::Bool(true));
    for t in (0..250_000_000u64).step_by(10_000_000) {
        run(&mut rt, t);
    }
    assert_eq!(rt.read_field("MotorRun"), Value::Bool(true));
    // probe captured T_Start.Q high before AND
    let pname = names
        .iter()
        .find(|n| n.starts_with("__probe_"))
        .unwrap()
        .to_string();
    assert_eq!(rt.read_field(&pname), Value::Bool(true));
    // drop start → TON.Q falls → motor off
    rt.write_field(start_field, &Value::Bool(false));
    run(&mut rt, 300_000_000);
    assert_eq!(rt.read_field("MotorRun"), Value::Bool(false));
}

/// positional ladder fixture: blocks on one rung band, NO wires —
/// the import/hand-authored shape that must lower by position.
fn positional_ld_project(blocks: Vec<Block>) -> FbdProject {
    FbdProject {
        schema: SCHEMA_ID.into(),
        project: "pld".into(),
        data_types: vec![],
        global_vars: vec![],
        pous: vec![Pou {
            id: "p1".into(),
            name: "P".into(),
            kind: PouKind::Program,
            ret_ty: None,
            en_eno: "relaxed".into(),
            interface: vec![
                IfaceVar {
                    name: "c1".into(),
                    kind: IfaceKind::VarInput,
                    ty: "BOOL".into(),
                    init: None,
                    at: None,
                    retain: false,
                },
                IfaceVar {
                    name: "c2".into(),
                    kind: IfaceKind::VarInput,
                    ty: "BOOL".into(),
                    init: None,
                    at: None,
                    retain: false,
                },
                IfaceVar {
                    name: "q1".into(),
                    kind: IfaceKind::VarOutput,
                    ty: "BOOL".into(),
                    init: None,
                    at: None,
                    retain: false,
                },
            ],
            networks: vec![Network {
                id: "n1".into(),
                kind: NetworkKind::Ladder,
                label: String::new(),
                comments: vec![],
                assocs: vec![],
                labels: vec![],
                jumps: vec![],
                returns: vec![],
                blocks,
                wires: vec![],
            }],
        }],
        tasks: vec![Task {
            name: "MAIN".into(),
            period_ns: 10_000_000,
            priority: 0,
            programs: vec!["p1".into()],
            kind: "cyclic".into(),
            trigger: None,
        }],
    }
}

fn plain_var(id: u64, role: VarRole, name: &str, x: u32, y: u32) -> Block {
    var_block(id, role, name, None, x, y)
}

#[test]
fn ladder_positional_fb_executes_power_flow() {
    // c1 —[TON t1]— q1 positionally: flow feeds IN, the timer
    // executes every scan (reset must work), Q continues the flow.
    let p = positional_ld_project(vec![
        plain_var(1, VarRole::In, "c1", 0, 4),
        fb_block(2, "TON", "t1", &[("PT", "T#200ms")], 4, 4),
        plain_var(3, VarRole::Out, "q1", 8, 4),
    ]);
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);

    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    let run = |rt: &mut Rt, t: u64| {
        rt.now_ns = t;
        rt.exec_all(&ctx, stmts);
    };
    // contact open: timer never starts, coil stays off
    for t in (0..300_000_000u64).step_by(10_000_000) {
        run(&mut rt, t);
    }
    assert_eq!(rt.read_field("q1"), Value::Bool(false));
    // press: coil energizes only after PT elapses
    rt.write_field("c1", &Value::Bool(true));
    run(&mut rt, 310_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(false), "still timing");
    for t in (320_000_000..520_000_000u64).step_by(10_000_000) {
        run(&mut rt, t);
    }
    assert_eq!(rt.read_field("q1"), Value::Bool(true), "timed out");
    // release: the coil must drop on the very next scan — proof the
    // FB body executes unconditionally (a gated FB would freeze)
    rt.write_field("c1", &Value::Bool(false));
    run(&mut rt, 530_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(false), "reset");
}

#[test]
fn ladder_positional_series_continuation_through_fb() {
    // c1 —[TON]— c2 —(q1): downstream contact re-ANDs the fb output.
    let p = positional_ld_project(vec![
        plain_var(1, VarRole::In, "c1", 0, 4),
        fb_block(2, "TON", "t1", &[("PT", "T#100ms")], 4, 4),
        plain_var(3, VarRole::In, "c2", 8, 4),
        plain_var(4, VarRole::Out, "q1", 12, 4),
    ]);
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);
    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    let run = |rt: &mut Rt, t: u64| {
        rt.now_ns = t;
        rt.exec_all(&ctx, stmts);
    };
    // c1 pressed, c2 open: timer times out but coil stays off
    rt.write_field("c1", &Value::Bool(true));
    for t in (0..200_000_000u64).step_by(10_000_000) {
        run(&mut rt, t);
    }
    assert_eq!(rt.read_field("q1"), Value::Bool(false));
    // close c2: power flows
    rt.write_field("c2", &Value::Bool(true));
    run(&mut rt, 210_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(true));
    // re-open c2: coil drops even though the timer output is still up
    rt.write_field("c2", &Value::Bool(false));
    run(&mut rt, 220_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(false));
}

#[test]
fn ladder_positional_matches_series_wired() {
    // equivalence: the same rung frozen into series wires (what the
    // LD editor emits) must behave identically at runtime.
    let positional = positional_ld_project(vec![
        plain_var(1, VarRole::In, "c1", 0, 4),
        fb_block(2, "TON", "t1", &[("PT", "T#100ms")], 4, 4),
        plain_var(3, VarRole::Out, "q1", 8, 4),
    ]);
    let mut wired = positional_ld_project(vec![
        plain_var(1, VarRole::In, "c1", 0, 4),
        fb_block(2, "TON", "t1", &[("PT", "T#100ms")], 4, 4),
        plain_var(3, VarRole::Out, "q1", 8, 4),
    ]);
    wired.pous[0].networks[0].wires = vec![
        wire(10, (1, PortSel::Index(0)), &[(2, PortSel::Index(0))], false),
        wire(11, (2, PortSel::Index(0)), &[(3, PortSel::Index(0))], false),
    ];
    let behavior = |p: &FbdProject| -> Vec<bool> {
        let out = lower(p);
        assert!(errors(&out).is_empty(), "{:?}", out.diags);
        let pou = &out.module.pous[0];
        let layout = layout_program(&out.module, pou);
        let mut blob = vec![0u8; layout.total_size as usize + 64];
        let ctx = program_ctx(&layout);
        let Body::Stmts(stmts) = &pou.body else {
            panic!()
        };
        let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
        let mut trace = Vec::new();
        rt.write_field("c1", &Value::Bool(true));
        for t in (0..200_000_000u64).step_by(10_000_000) {
            rt.now_ns = t;
            rt.exec_all(&ctx, stmts);
            trace.push(rt.read_field("q1") == Value::Bool(true));
        }
        rt.write_field("c1", &Value::Bool(false));
        rt.now_ns = 210_000_000;
        rt.exec_all(&ctx, stmts);
        trace.push(rt.read_field("q1") == Value::Bool(true));
        trace
    };
    assert_eq!(behavior(&positional), behavior(&wired));
}

#[test]
fn algebraic_cycle_rejected() {
    // AND feeds OR feeds AND — no state element → FBD004
    let mut p = debounce_project();
    let net = &mut p.pous[0].networks[0];
    net.blocks = vec![
        op_block(1, "AND", 10, 0),
        op_block(2, "OR", 20, 0),
        var_block(3, VarRole::Out, "x", Some("%QX0.0"), 30, 0),
    ];
    net.wires = vec![
        wire(10, (1, PortSel::Index(0)), &[(2, PortSel::Index(0))], false),
        wire(11, (2, PortSel::Index(0)), &[(1, PortSel::Index(0))], false),
        wire(12, (2, PortSel::Index(0)), &[(3, PortSel::Index(0))], false),
    ];
    let out = lower(&p);
    let errs = errors(&out);
    assert!(
        errs.iter().any(|d| d.code == codes::ALG_CYCLE),
        "{:?}",
        out.diags
    );
}

#[test]
fn feedback_through_fb_is_legal() {
    // FB.Q → NOT → FB.IN: cycle through state is legal
    let mut p = debounce_project();
    let net = &mut p.pous[0].networks[0];
    net.blocks = vec![
        var_block(1, VarRole::In, "en", Some("%IX0.0"), 0, 0),
        fb_block(2, "SR", "ff", &[], 10, 0),
        op_block(3, "NOT", 20, 4),
        var_block(4, VarRole::Out, "q", Some("%QX0.0"), 30, 0),
    ];
    net.wires = vec![
        wire(10, (1, PortSel::Index(0)), &[(2, PortSel::Index(0))], false), // en → S1
        wire(
            11,
            (2, PortSel::Name("Q1".into())),
            &[(3, PortSel::Index(0))],
            false,
        ),
        wire(12, (3, PortSel::Index(0)), &[(2, PortSel::Index(1))], false), // NOT.Q → R
        wire(
            13,
            (2, PortSel::Name("Q1".into())),
            &[(4, PortSel::Index(0))],
            false,
        ),
    ];
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);

    // semantics: en pulse sets Q1; NOT(Q1) then clears next cycle
    // → the SR's own output feeds back through previous-cycle values.
    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    rt.write_field("en", &Value::Bool(true));
    rt.exec_all(&ctx, stmts);
    rt.write_field("en", &Value::Bool(false));
    assert_eq!(rt.read_field("q"), Value::Bool(true));
}

#[test]
fn feedback_through_var_store_is_legal() {
    // Beremiz CounterFBD: Cnt → ADD(Cnt,1) → SEL(Reset ? ResetVal : sum)
    // → Cnt. The in-out register's read-port sees the pre-store value —
    // the same legal-feedback rule as FB instances.
    let mut p = debounce_project();
    p.global_vars = vec![IfaceVar {
        name: "ResetCounterValue".into(),
        kind: IfaceKind::Var,
        ty: "INT".into(),
        init: Some("17".into()),
        at: None,
        retain: false,
    }];
    p.pous[0].interface = vec![
        IfaceVar {
            name: "Reset".into(),
            kind: IfaceKind::VarInput,
            ty: "BOOL".into(),
            init: None,
            at: Some("%IX0.0".into()),
            retain: false,
        },
        IfaceVar {
            name: "OUT".into(),
            kind: IfaceKind::VarOutput,
            ty: "INT".into(),
            init: None,
            at: None,
            retain: false,
        },
        IfaceVar {
            name: "Cnt".into(),
            kind: IfaceKind::Var,
            ty: "INT".into(),
            init: Some("0".into()),
            at: None,
            retain: false,
        },
    ];
    let net = &mut p.pous[0].networks[0];
    net.blocks = vec![
        var_block(1, VarRole::In, "Reset", Some("%IX0.0"), 0, 0),
        var_block(2, VarRole::Out, "OUT", None, 30, 0),
        var_block(3, VarRole::InOut, "Cnt", None, 20, 0),
        op_block(4, "ADD", 10, 0),
        var_block(5, VarRole::In, "ResetCounterValue", None, 0, 2),
        var_block(6, VarRole::In, "1", None, 0, 4),
        op_block(7, "SEL", 10, 2),
    ];
    net.wires = vec![
        wire(
            39,
            (3, PortSel::Index(0)),
            &[(2, PortSel::Index(0)), (4, PortSel::Index(1))],
            false,
        ),
        wire(
            40,
            (7, PortSel::Name("OUT".into())),
            &[(3, PortSel::Index(0))],
            false,
        ),
        wire(41, (6, PortSel::Index(0)), &[(4, PortSel::Index(0))], false),
        wire(42, (1, PortSel::Index(0)), &[(7, PortSel::Index(0))], false),
        wire(
            43,
            (4, PortSel::Name("OUT".into())),
            &[(7, PortSel::Index(1))],
            false,
        ),
        wire(44, (5, PortSel::Index(0)), &[(7, PortSel::Index(2))], false),
    ];
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);

    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    rt.write_field("Cnt", &Value::I(0));
    rt.write_field("GVL.ResetCounterValue", &Value::I(17));
    rt.write_field("Reset", &Value::Bool(false));
    // two scans: Cnt 0→1→2, OUT tracks the NEW value each scan
    rt.exec_all(&ctx, stmts);
    assert_eq!(rt.read_field("Cnt").as_i64(), 1);
    assert_eq!(rt.read_field("OUT").as_i64(), 1);
    rt.exec_all(&ctx, stmts);
    assert_eq!(rt.read_field("Cnt").as_i64(), 2);
    assert_eq!(rt.read_field("OUT").as_i64(), 2);
    // Reset loads the preset; releasing resumes incrementing
    rt.write_field("Reset", &Value::Bool(true));
    rt.exec_all(&ctx, stmts);
    assert_eq!(rt.read_field("Cnt").as_i64(), 17);
    assert_eq!(rt.read_field("OUT").as_i64(), 17);
    rt.write_field("Reset", &Value::Bool(false));
    rt.exec_all(&ctx, stmts);
    assert_eq!(rt.read_field("Cnt").as_i64(), 18);
}

#[test]
fn ladder_feedback_through_var_store_is_legal() {
    // Beremiz CounterLD: same register cycle as CounterFBD but inside
    // a ladder network over data taps — Cnt → ADD → SEL → Cnt, with
    // Out downstream of the store and Reset as a power contact.
    let mut p = debounce_project();
    p.pous[0].kind = PouKind::FunctionBlock;
    p.global_vars = vec![IfaceVar {
        name: "ResetCounterValue".into(),
        kind: IfaceKind::Var,
        ty: "INT".into(),
        init: Some("17".into()),
        at: None,
        retain: false,
    }];
    p.pous[0].interface = vec![
        IfaceVar {
            name: "Reset".into(),
            kind: IfaceKind::VarInput,
            ty: "BOOL".into(),
            init: None,
            at: Some("%IX0.0".into()),
            retain: false,
        },
        IfaceVar {
            name: "Out".into(),
            kind: IfaceKind::VarOutput,
            ty: "INT".into(),
            init: None,
            at: None,
            retain: false,
        },
        IfaceVar {
            name: "Cnt".into(),
            kind: IfaceKind::Var,
            ty: "INT".into(),
            init: Some("0".into()),
            at: None,
            retain: false,
        },
        IfaceVar {
            name: "ResetCounterValue".into(),
            kind: IfaceKind::VarExternal,
            ty: "INT".into(),
            init: None,
            at: None,
            retain: false,
        },
    ];
    let net = &mut p.pous[0].networks[0];
    net.kind = NetworkKind::Ladder;
    let dv = |id: u64, role: VarRole, name: &str, x: u32, y: u32| {
        let mut b = var_block(id, role, name, None, x, y);
        b.flow = Some(VarFlow::Data);
        b
    };
    net.blocks = vec![
        dv(2, VarRole::Out, "Out", 30, 0),
        dv(3, VarRole::InOut, "Cnt", 20, 0),
        op_block(4, "ADD", 10, 0),
        dv(5, VarRole::In, "ResetCounterValue", 0, 2),
        dv(6, VarRole::In, "1", 0, 4),
        op_block(7, "SEL", 10, 2),
        var_block(9, VarRole::In, "Reset", Some("%IX0.0"), 0, 6),
    ];
    net.wires = vec![
        wire(
            30,
            (3, PortSel::Index(0)),
            &[(2, PortSel::Index(0)), (4, PortSel::Index(1))],
            false,
        ),
        wire(
            31,
            (7, PortSel::Name("OUT".into())),
            &[(3, PortSel::Index(0))],
            false,
        ),
        wire(32, (6, PortSel::Index(0)), &[(4, PortSel::Index(0))], false),
        wire(33, (9, PortSel::Index(0)), &[(7, PortSel::Index(0))], false),
        wire(
            34,
            (4, PortSel::Name("OUT".into())),
            &[(7, PortSel::Index(1))],
            false,
        ),
        wire(35, (5, PortSel::Index(0)), &[(7, PortSel::Index(2))], false),
    ];
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);

    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    rt.write_field("Cnt", &Value::I(0));
    rt.write_field("GVL.ResetCounterValue", &Value::I(17));
    rt.write_field("Reset", &Value::Bool(false));
    rt.exec_all(&ctx, stmts);
    assert_eq!(rt.read_field("Cnt").as_i64(), 1);
    assert_eq!(rt.read_field("Out").as_i64(), 1);
    rt.exec_all(&ctx, stmts);
    assert_eq!(rt.read_field("Cnt").as_i64(), 2);
    assert_eq!(rt.read_field("Out").as_i64(), 2);
    rt.write_field("Reset", &Value::Bool(true));
    rt.exec_all(&ctx, stmts);
    assert_eq!(rt.read_field("Cnt").as_i64(), 17);
    rt.write_field("Reset", &Value::Bool(false));
    rt.exec_all(&ctx, stmts);
    assert_eq!(rt.read_field("Cnt").as_i64(), 18);
}

#[test]
fn sel_lowers_to_if() {
    let mut p = debounce_project();
    let net = &mut p.pous[0].networks[0];
    net.blocks = vec![
        var_block(1, VarRole::In, "g", Some("%IX0.0"), 0, 0),
        var_block(2, VarRole::In, "a", None, 0, 2),
        var_block(3, VarRole::In, "b", None, 0, 4),
        op_block(4, "SEL", 10, 2),
        var_block(5, VarRole::Out, "o", None, 20, 2),
    ];
    net.wires = vec![
        wire(10, (1, PortSel::Index(0)), &[(4, PortSel::Index(0))], false),
        wire(11, (2, PortSel::Index(0)), &[(4, PortSel::Index(1))], false),
        wire(12, (3, PortSel::Index(0)), &[(4, PortSel::Index(2))], false),
        wire(13, (4, PortSel::Index(0)), &[(5, PortSel::Index(0))], false),
    ];
    // a/b/o are plain iface vars
    p.pous[0].interface = vec![
        IfaceVar {
            name: "a".into(),
            kind: IfaceKind::Var,
            ty: "INT".into(),
            init: Some("3".into()),
            at: None,
            retain: false,
        },
        IfaceVar {
            name: "b".into(),
            kind: IfaceKind::Var,
            ty: "INT".into(),
            init: Some("7".into()),
            at: None,
            retain: false,
        },
        IfaceVar {
            name: "o".into(),
            kind: IfaceKind::Var,
            ty: "INT".into(),
            init: None,
            at: None,
            retain: false,
        },
    ];
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);
    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    // init runs decl inits? no — apply literal init manually
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    rt.write_field("a", &Value::I(3));
    rt.write_field("b", &Value::I(7));
    rt.write_field("g", &Value::Bool(false));
    rt.exec_all(&ctx, stmts);
    let o = rt.read_field("o").as_i64();
    assert_eq!(o, 3); // G=0 → IN0=a
}

#[test]
fn exec_order_collision_errors() {
    let mut p = debounce_project();
    p.pous[0].networks[0].blocks[0].exec_order = 5;
    p.pous[0].networks[0].blocks[1].exec_order = 5;
    let out = lower(&p);
    assert!(
        errors(&out)
            .iter()
            .any(|d| d.code == codes::ORDER_COLLISION),
        "{:?}",
        out.diags
    );
}

#[test]
fn undeclared_name_errors() {
    let mut p = debounce_project();
    p.pous[0].networks[0]
        .blocks
        .push(var_block(50, VarRole::In, "Ghost", None, 0, 20));
    let out = lower(&p);
    assert!(
        errors(&out).iter().any(|d| d.code == codes::UNDECLARED),
        "{:?}",
        out.diags
    );
}

#[test]
fn fan_in_errors() {
    let mut p = debounce_project();
    let net = &mut p.pous[0].networks[0];
    net.wires.push(wire(
        90,
        (13, PortSel::Index(0)),
        &[(12, PortSel::Index(0))],
        false,
    ));
    let out = lower(&p);
    assert!(
        errors(&out).iter().any(|d| d.code == codes::FAN_IN),
        "{:?}",
        out.diags
    );
}

/// FB POU with one VAR_IN_OUT member — host for FBD005/014 fixtures.
fn inout_host_project(dst: Block, extra_wire: Option<Wire>) -> FbdProject {
    let mut p = debounce_project();
    // user FB: Accum — VAR_IN_OUT total : DINT
    p.pous.push(Pou {
        id: "fb_acc".into(),
        name: "ACCUM".into(),
        kind: PouKind::FunctionBlock,
        ret_ty: None,
        en_eno: "relaxed".into(),
        interface: vec![IfaceVar {
            name: "total".into(),
            kind: IfaceKind::VarInOut,
            ty: "DINT".into(),
            init: None,
            at: None,
            retain: false,
        }],
        networks: vec![],
    });
    // declare a DINT var to serve as legal inout storage
    p.pous[0].interface.push(IfaceVar {
        name: "AccTotal".into(),
        kind: IfaceKind::Var,
        ty: "DINT".into(),
        init: None,
        at: None,
        retain: false,
    });
    let net = &mut p.pous[0].networks[0];
    net.blocks.retain(|b| b.id != 15);
    net.wires.retain(|w| w.id != 43);
    let mut blocks = vec![
        fb_block(60, "ACCUM", "Acc1", &[], 20, 10),
        var_block(61, VarRole::Out, "MotorRun", Some("%QX0.0"), 30, 6),
        dst,
    ];
    net.blocks.append(&mut blocks);
    net.wires.push(wire(
        62,
        (60, PortSel::Index(0)),
        &[(61, PortSel::Index(0))],
        false,
    ));
    if let Some(w) = extra_wire {
        net.wires.push(w);
    }
    p
}

#[test]
fn inout_literal_param_errors() {
    // inout pin fed by param literal → FBD005
    let mut p = inout_host_project(var_block(70, VarRole::In, "AccTotal", None, 1, 10), None);
    p.pous[0].networks[0]
        .blocks
        .iter_mut()
        .find(|b| b.id == 60)
        .unwrap()
        .params
        .insert("total".into(), "42".into());
    let out = lower(&p);
    assert!(
        errors(&out).iter().any(|d| d.code == codes::INOUT_STORAGE),
        "{:?}",
        out.diags
    );
}

#[test]
fn inout_expr_chain_errors() {
    // inout pin fed by an operator output → FBD014
    let mut add = op_block(70, "ADD", 10, 10);
    add.params.insert("IN0".into(), "1".into());
    add.params.insert("IN1".into(), "2".into());
    let p = inout_host_project(
        add,
        Some(wire(
            71,
            (70, PortSel::Index(0)),
            &[(60, PortSel::Index(0))],
            false,
        )),
    );
    let out = lower(&p);
    assert!(
        errors(&out).iter().any(|d| d.code == codes::INOUT_EXPR),
        "{:?}",
        out.diags
    );
}

#[test]
fn inout_storage_ref_ok() {
    // inout pin fed by a var block → no FBD005/014
    let p = inout_host_project(
        var_block(70, VarRole::In, "AccTotal", None, 1, 10),
        Some(wire(
            71,
            (70, PortSel::Index(0)),
            &[(60, PortSel::Index(0))],
            false,
        )),
    );
    let out = lower(&p);
    let errs = errors(&out);
    assert!(
        !errs
            .iter()
            .any(|d| d.code == codes::INOUT_STORAGE || d.code == codes::INOUT_EXPR),
        "{:?}",
        out.diags
    );
}

#[test]
fn bool_input_to_arith_errors() {
    // AND is fine; feeding a BOOL var to ADD triggers FBD009
    let mut p = debounce_project();
    let net = &mut p.pous[0].networks[0];
    net.blocks.retain(|b| b.id != 14 && b.id != 15);
    net.wires.retain(|w| w.id != 42 && w.id != 43);
    net.blocks.push(op_block(20, "ADD", 20, 6));
    net.blocks.push(var_block(
        21,
        VarRole::Out,
        "MotorRun",
        Some("%QX0.0"),
        30,
        6,
    ));
    net.wires.push(wire(
        44,
        (12, PortSel::Name("Q".into())),
        &[(20, PortSel::Index(0))],
        false,
    ));
    net.wires.push(wire(
        45,
        (20, PortSel::Index(0)),
        &[(21, PortSel::Index(0))],
        false,
    ));
    let out = lower(&p);
    assert!(
        errors(&out).iter().any(|d| d.code == codes::ANY_UNRESOLVED),
        "{:?}",
        out.diags
    );
}

#[test]
fn bare_duration_param_accepted_as_time_literal() {
    // users type `3s` in param fields — the T# prefix is optional
    // because no int/real literal carries trailing unit letters.
    let p = positional_ld_project(vec![
        plain_var(1, VarRole::In, "c1", 0, 4),
        fb_block(2, "TON", "t1", &[("PT", "3s")], 4, 4),
        plain_var(3, VarRole::Out, "q1", 8, 4),
    ]);
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);

    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    let run = |rt: &mut Rt, t: u64| {
        rt.now_ns = t;
        rt.exec_all(&ctx, stmts);
    };
    rt.write_field("c1", &Value::Bool(true));
    for t in (0..2_900_000_000u64).step_by(100_000_000) {
        run(&mut rt, t);
    }
    assert_eq!(rt.read_field("q1"), Value::Bool(false), "before 3 s");
    for t in (3_000_000_000..3_300_000_000u64).step_by(100_000_000) {
        run(&mut rt, t);
    }
    assert_eq!(rt.read_field("q1"), Value::Bool(true), "after 3 s");
}

#[test]
fn composite_and_fractional_bare_durations() {
    use tplc_mir::ir::Lit;
    for (text, ns) in [
        ("200ms", 200_000_000i64),
        ("1.5s", 1_500_000_000),
        ("1h30m", 5_400_000_000_000),
        ("T#3s", 3_000_000_000),
        ("-3s", -3_000_000_000),
    ] {
        match fbd_lower::parse_lit(text) {
            Ok(Lit::TimeNs(v)) => assert_eq!(v, ns, "{text}"),
            other => panic!("{text} must parse as a time literal, got {other:?}"),
        }
    }
    /* numeric forms unchanged — durations must not swallow them */
    assert!(matches!(fbd_lower::parse_lit("42"), Ok(Lit::Int(42))));
    assert!(matches!(fbd_lower::parse_lit("3.14"), Ok(Lit::Real(v)) if v == 3.14));
    assert!(
        fbd_lower::parse_lit("3x").is_err(),
        "unknown unit still errors"
    );
}

#[test]
fn malformed_duration_param_reports_once_with_format_hint() {
    let mut p = debounce_project();
    p.pous[0].networks[0].blocks[1]
        .params
        .insert("PT".into(), "3ss".into());
    let out = lower(&p);
    let parse_errors: Vec<_> = errors(&out)
        .into_iter()
        .filter(|d| d.code == codes::PARSE)
        .collect();
    assert_eq!(parse_errors.len(), 1, "{:?}", out.diags);
    assert!(
        parse_errors[0].message.contains("param PT"),
        "{:?}",
        parse_errors[0]
    );
    assert!(
        parse_errors[0].message.contains("3s"),
        "{:?}",
        parse_errors[0]
    );
    assert!(
        parse_errors[0].message.contains("500ms"),
        "{:?}",
        parse_errors[0]
    );
}

/* ---------------- additional builtin timers ---------------- */

#[test]
fn t_retrig_ladder_restarts_pulse() {
    let p = positional_ld_project(vec![
        plain_var(1, VarRole::In, "c1", 0, 4),
        fb_block(2, "T_RETRIG", "t1", &[("PT", "500ms")], 4, 4),
        plain_var(3, VarRole::Out, "q1", 8, 4),
    ]);
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);
    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    let run = |rt: &mut Rt, t: u64| {
        rt.now_ns = t;
        rt.exec_all(&ctx, stmts);
    };
    rt.write_field("c1", &Value::Bool(true));
    run(&mut rt, 0);
    run(&mut rt, 100_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(true));
    rt.write_field("c1", &Value::Bool(false));
    run(&mut rt, 200_000_000);
    assert_eq!(
        rt.read_field("q1"),
        Value::Bool(true),
        "pulse survives IN low"
    );
    // retrigger at t=250ms — without it the pulse would die at t=500ms
    rt.write_field("c1", &Value::Bool(true));
    run(&mut rt, 250_000_000);
    rt.write_field("c1", &Value::Bool(false));
    run(&mut rt, 700_000_000);
    assert_eq!(
        rt.read_field("q1"),
        Value::Bool(true),
        "retrigger extended the pulse"
    );
    run(&mut rt, 760_000_000);
    assert_eq!(
        rt.read_field("q1"),
        Value::Bool(false),
        "ends PT after last trigger"
    );
}

#[test]
fn t_blink_ladder_oscillates() {
    let p = positional_ld_project(vec![
        plain_var(1, VarRole::In, "c1", 0, 4),
        fb_block(2, "T_BLINK", "t1", &[("PT", "100ms")], 4, 4),
        plain_var(3, VarRole::Out, "q1", 8, 4),
    ]);
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);
    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    let run = |rt: &mut Rt, t: u64| {
        rt.now_ns = t;
        rt.exec_all(&ctx, stmts);
    };
    rt.write_field("c1", &Value::Bool(true));
    run(&mut rt, 0);
    assert_eq!(rt.read_field("q1"), Value::Bool(true), "Q high on IN↑");
    run(&mut rt, 100_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(false), "toggle at PT");
    run(&mut rt, 200_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(true), "toggle at 2×PT");
    rt.write_field("c1", &Value::Bool(false));
    run(&mut rt, 250_000_000);
    assert_eq!(
        rt.read_field("q1"),
        Value::Bool(false),
        "IN low forces Q low"
    );
    rt.write_field("c1", &Value::Bool(true));
    run(&mut rt, 300_000_000);
    assert_eq!(
        rt.read_field("q1"),
        Value::Bool(true),
        "restart on next IN↑"
    );
    run(&mut rt, 400_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(false), "toggle resumes");
}

#[test]
fn t_watchdog_ladder_times_out_without_kick() {
    let p = positional_ld_project(vec![
        plain_var(1, VarRole::In, "c1", 0, 4),
        fb_block(2, "T_WATCHDOG", "t1", &[("PT", "500ms")], 4, 4),
        plain_var(3, VarRole::Out, "q1", 8, 4),
    ]);
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);
    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    let run = |rt: &mut Rt, t: u64| {
        rt.now_ns = t;
        rt.exec_all(&ctx, stmts);
    };
    run(&mut rt, 0); // arms the watchdog — no kick yet
    run(&mut rt, 499_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(false));
    run(&mut rt, 500_000_000);
    assert_eq!(
        rt.read_field("q1"),
        Value::Bool(true),
        "timeout without kick"
    );
    // kick: IN rising edge clears Q and restarts the window
    rt.write_field("c1", &Value::Bool(true));
    run(&mut rt, 600_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(false), "kick clears alarm");
    rt.write_field("c1", &Value::Bool(false));
    run(&mut rt, 1_099_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(false));
    run(&mut rt, 1_100_000_000);
    assert_eq!(rt.read_field("q1"), Value::Bool(true), "times out again");
}

/// FBD fixture: c1→IN, r1→R, PT param, Q→q1, ET→et1.
fn accum_fbd_project() -> FbdProject {
    FbdProject {
        schema: SCHEMA_ID.into(),
        project: "acc".into(),
        data_types: vec![],
        global_vars: vec![],
        pous: vec![Pou {
            id: "p1".into(),
            name: "P".into(),
            kind: PouKind::Program,
            ret_ty: None,
            en_eno: "relaxed".into(),
            interface: vec![
                IfaceVar {
                    name: "c1".into(),
                    kind: IfaceKind::VarInput,
                    ty: "BOOL".into(),
                    init: None,
                    at: None,
                    retain: false,
                },
                IfaceVar {
                    name: "r1".into(),
                    kind: IfaceKind::VarInput,
                    ty: "BOOL".into(),
                    init: None,
                    at: None,
                    retain: false,
                },
                IfaceVar {
                    name: "q1".into(),
                    kind: IfaceKind::VarOutput,
                    ty: "BOOL".into(),
                    init: None,
                    at: None,
                    retain: false,
                },
                IfaceVar {
                    name: "et1".into(),
                    kind: IfaceKind::VarOutput,
                    ty: "TIME".into(),
                    init: None,
                    at: None,
                    retain: false,
                },
            ],
            networks: vec![Network {
                id: "n1".into(),
                kind: NetworkKind::Fbd,
                label: String::new(),
                comments: vec![],
                assocs: vec![],
                labels: vec![],
                jumps: vec![],
                returns: vec![],
                blocks: vec![
                    var_block(1, VarRole::In, "c1", None, 1, 4),
                    fb_block(2, "T_ACCUM", "t1", &[("PT", "1s")], 6, 4),
                    var_block(3, VarRole::In, "r1", None, 1, 10),
                    var_block(4, VarRole::Out, "q1", None, 14, 6),
                    var_block(5, VarRole::Out, "et1", None, 14, 12),
                ],
                wires: vec![
                    wire(10, (1, PortSel::Index(0)), &[(2, PortSel::Index(0))], false),
                    wire(11, (3, PortSel::Index(0)), &[(2, PortSel::Index(1))], false),
                    wire(
                        12,
                        (2, PortSel::Name("Q".into())),
                        &[(4, PortSel::Index(0))],
                        false,
                    ),
                    wire(
                        13,
                        (2, PortSel::Name("ET".into())),
                        &[(5, PortSel::Index(0))],
                        false,
                    ),
                ],
            }],
        }],
        tasks: vec![Task {
            name: "MAIN".into(),
            period_ns: 10_000_000,
            priority: 0,
            programs: vec!["p1".into()],
            kind: "cyclic".into(),
            trigger: None,
        }],
    }
}

#[test]
fn t_accum_fbd_accumulates_and_resets() {
    let p = accum_fbd_project();
    let out = lower(&p);
    assert!(errors(&out).is_empty(), "{:?}", out.diags);
    let pou = &out.module.pous[0];
    let layout = layout_program(&out.module, pou);
    let mut blob = vec![0u8; layout.total_size as usize + 64];
    let ctx = program_ctx(&layout);
    let Body::Stmts(stmts) = &pou.body else {
        panic!()
    };
    let mut rt = Rt::new(&mut blob, &layout, &out.module, 0);
    let run = |rt: &mut Rt, t: u64| {
        rt.now_ns = t;
        rt.exec_all(&ctx, stmts);
    };
    rt.write_field("c1", &Value::Bool(true));
    run(&mut rt, 0);
    run(&mut rt, 400_000_000);
    assert_eq!(rt.read_field("et1"), Value::Time(400_000_000));
    // IN low: ET holds
    rt.write_field("c1", &Value::Bool(false));
    run(&mut rt, 600_000_000);
    assert_eq!(rt.read_field("et1"), Value::Time(400_000_000));
    // IN high again: accumulation resumes from where it stopped
    rt.write_field("c1", &Value::Bool(true));
    run(&mut rt, 1_000_000_000);
    assert_eq!(rt.read_field("et1"), Value::Time(800_000_000));
    run(&mut rt, 1_200_000_000);
    assert_eq!(rt.read_field("et1"), Value::Time(1_000_000_000));
    assert_eq!(rt.read_field("q1"), Value::Bool(true), "Q at PT");
    // R resets ET and Q even while IN stays high
    rt.write_field("r1", &Value::Bool(true));
    run(&mut rt, 1_300_000_000);
    assert_eq!(rt.read_field("et1"), Value::Time(0));
    assert_eq!(rt.read_field("q1"), Value::Bool(false));
    rt.write_field("r1", &Value::Bool(false));
    run(&mut rt, 1_700_000_000);
    assert_eq!(rt.read_field("et1"), Value::Time(400_000_000));
}
