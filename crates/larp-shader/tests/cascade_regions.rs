// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// The tile combines four console waves. Inactive lanes must still arrive at every
// shared-memory rendezvous, even after an early material match or a nonlocal jump.
const CASCADES: &str = include_str!("../../../shaders/replace/191ecaed66eea3b1.compute.hlsl");

#[test]
fn tile_exchange_stays_outside_divergent_regions() {
    let (_, body) = CASCADES.split_once("void main(").unwrap();
    let mut depth = 0i32;
    let mut exchanges = Vec::new();
    for line in body.lines().skip(1) {
        let line = line.split("//").next().unwrap().trim();
        assert!(!line.contains("return"));
        if line.contains("GroupMemoryBarrierWithGroupSync") || line.contains("wave_flags[") {
            assert_eq!(depth, 1, "{line}");
            exchanges.push(line);
        }
        for ch in line.chars() {
            depth += i32::from(ch == '{') - i32::from(ch == '}');
        }
    }
    assert_eq!(depth, 0);
    let sync = "GroupMemoryBarrierWithGroupSync();";
    assert_eq!(
        exchanges,
        [
            "if (gi < 8u) wave_flags[gi] = 0u;",
            sync,
            "if (live && vcc) wave_flags[0u * 4u + (gi >> 6u)] = 1u;",
            sync,
            "bool wave_any0 = wave_flags[0u * 4u + (gi >> 6u)] != 0u;",
            "if (live && vcc) wave_flags[1u * 4u + (gi >> 6u)] = 1u;",
            sync,
            "bool wave_any1 = wave_flags[1u * 4u + (gi >> 6u)] != 0u;",
        ]
    );
}

#[test]
fn material_exits_rejoin_at_the_exec_restore() {
    let (_, chain) = CASCADES.split_once("do {").unwrap();
    let (body, join) = chain.split_once("} while (false); // 005ec").unwrap();
    assert_eq!(body.matches("if (!ex) break;").count(), 26);
    assert!(!body.contains("live ="));
    assert!(join.trim_start().starts_with("ex = m0; // 005ec"));
}
