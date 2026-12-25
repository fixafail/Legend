// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Specialise an oversized mesh interface after lowering and optimisation.
//! The pixel stage selects whole fields. Register packing, half conversion,
//! live channels, system values and the original binding plans stay intact.
//! See also LarpCity #3386 and NonbigR's linked shader measurements.

use super::container::{MESH_OUTPUT_LIMIT, SigElement, mesh_output_bytes};
use super::{Container, FourCC, HostShader, HwStage, ShaderError, shader::Shader};
use crate::dxbc::{u16_at, u32_at};
use std::cell::RefCell;

fn fields(c: &Container<'_>, part: FourCC) -> Result<Vec<SigElement>, ShaderError> {
    let bytes = c
        .part(part)
        .ok_or(ShaderError::Malformed("missing stage signature"))?
        .data;
    let n = u32_at(bytes, 0)? as usize;
    let start = u32_at(bytes, 4)? as usize;
    if start < 8 || start > bytes.len() || n > (bytes.len() - start) / 32 {
        return Err(ShaderError::Malformed("invalid stage signature extent"));
    }
    super::signature(bytes)
}

/// Inspect the final PC declaration, including primitive attributes and
/// the maxima after the existing one-output-per-lane bound.
pub fn needs_link(dxil: &[u8]) -> Result<bool, ShaderError> {
    let c = Container::parse(dxil)?;
    let p = c
        .part(FourCC::PSV0)
        .ok_or(ShaderError::Malformed("missing mesh PSV"))?
        .data;
    if u32_at(p, 0)? < 36 || p.get(28) != Some(&13) {
        return Err(ShaderError::Malformed("expected a mesh PSV"));
    }
    let vertices = u32::from(u16_at(p, 16)?);
    let primitives = u32::from(u16_at(p, 18)?);
    let outputs = fields(&c, FourCC::OSG1)?;
    let prims = fields(&c, FourCC::PSG1)?;
    Ok(mesh_output_bytes(&outputs, &prims, vertices, primitives) > MESH_OUTPUT_LIMIT)
}

enum Link {
    Pixel,
    Mesh(Vec<SigElement>),
    Compute(super::mesh_compute::Capture),
}

thread_local! {
    static REQUEST: RefCell<Option<Link>> = const { RefCell::new(None) };
}

// All translation retries see the same interface. Restore the previous
// request on every exit, including an unwinding translator on a worker.
fn scoped<T>(link: Link, run: impl FnOnce() -> T) -> T {
    struct Restore(Option<Link>);
    impl Drop for Restore {
        fn drop(&mut self) {
            REQUEST.replace(self.0.take());
        }
    }
    let _guard = Restore(REQUEST.replace(Some(link)));
    run()
}

// Legend[FAC] (FiXaFAiL): compute capture requires the original thread indices.
pub(super) fn is_compute_request() -> bool {
    REQUEST.with_borrow(|r| matches!(r, Some(Link::Compute(_))))
}

pub(super) fn with_compute<T>(capture: super::mesh_compute::Capture, run: impl FnOnce() -> T) -> T {
    scoped(Link::Compute(capture), run)
}

/// Translate the real consumer first, including its quad variant.
pub fn pixel(source: &[u8], quad: bool) -> Result<HostShader, ShaderError> {
    scoped(Link::Pixel, || {
        if quad {
            super::translate_quad_masked(source)
        } else {
            super::translate(source)
        }
    })
}

/// The consumer is the translated pixel program, or None for depth only.
pub fn mesh(source: &[u8], pixel: Option<&[u8]>) -> Result<HostShader, ShaderError> {
    let inputs = match pixel {
        None => Vec::new(),
        Some(dxil) => {
            let c = Container::parse(dxil)?;
            if c.part(FourCC::PSV0).and_then(|p| p.data.get(28)) != Some(&0) {
                return Err(ShaderError::Malformed("expected a pixel PSV"));
            }
            fields(&c, FourCC::ISG1)?
        }
    };
    let ms = scoped(Link::Mesh(inputs), || super::translate(source))?;
    if ms.stage != HwStage::Ms || needs_link(&ms.dxil)? {
        return Err(ShaderError::Unsupported {
            offset: 0,
            what: "mesh interface still exceeds the output budget",
        });
    }
    Ok(ms)
}

fn generic(e: &SigElement) -> bool {
    e.kind == 0
        && e.row.is_some()
        && !e
            .name
            .get(..3)
            .is_some_and(|s| s.eq_ignore_ascii_case("SV_"))
}

fn matches(output: &SigElement, input: &SigElement) -> bool {
    output.index == input.index && output.name.eq_ignore_ascii_case(&input.name)
}

fn mesh_fields(
    outputs: &[SigElement],
    prims: &[SigElement],
    inputs: &[SigElement],
) -> Result<Vec<bool>, &'static str> {
    let mut keep: Vec<_> = outputs.iter().chain(prims).map(|o| !generic(o)).collect();
    for input in inputs.iter().filter(|e| generic(e)) {
        let mut producers = outputs
            .iter()
            .chain(prims)
            .enumerate()
            .filter(|(_, o)| matches(o, input));
        let Some((id, output)) = producers.next() else {
            return Err("unmatched pixel input");
        };
        // Primitive outputs have their own packing space. D3D12 links
        // them by semantic and forces constant interpolation in the PS.
        let compatible = if id < outputs.len() {
            output.row == input.row && output.col == input.col
        } else {
            output.interp == 1
        };
        if producers.next().is_some()
            || keep[id]
            || !compatible
            || output.comp != input.comp
            || output.cols != input.cols
        {
            return Err("ambiguous or incompatible stage interface");
        }
        keep[id] = true;
    }
    // Only vertex IDs are remapped. Preserve all primitive stores and
    // include the full PSG1 in the final mesh output budget check.
    keep.truncate(outputs.len());
    Ok(keep)
}

pub(super) fn apply(s: &mut Shader) -> Result<(), &'static str> {
    REQUEST.with_borrow(|request| {
        let (fields, keep) = match request {
            None => return Ok(()),
            Some(Link::Pixel) if s.pixel => {
                let keep = s
                    .inputs
                    .iter()
                    .map(|e| !generic(e) || e.usage != 0 || matches!(e.interp, 6 | 7))
                    .collect();
                (&mut s.inputs, keep)
            }
            Some(Link::Mesh(inputs)) if s.mesh.is_some() => {
                let keep = mesh_fields(&s.outputs, &s.prims, inputs)?;
                (&mut s.outputs, keep)
            }
            Some(Link::Compute(capture)) => return super::mesh_compute::convert(s, capture),
            Some(_) => return Err("unexpected stage in mesh link"),
        };
        let mut ids = Vec::with_capacity(fields.len());
        let mut next = 0;
        fields.retain(|_| {
            let live = keep[ids.len()];
            ids.push(live.then_some(next));
            next += u32::from(live);
            live
        });
        if fields.len() != ids.len() {
            s.m.remap_interface(&ids, s.pixel)?;
        }
        Ok(())
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn field(row: u32) -> SigElement {
        SigElement {
            name: "TEXCOORD".into(),
            index: row,
            kind: 0,
            comp: 9,
            interp: 2,
            row: Some(row),
            col: 0,
            cols: 4,
            usage: 15,
            half: false,
        }
    }

    #[test]
    fn only_the_consumers_whole_fields_plus_system_outputs_survive() {
        let mut fields: Vec<_> = (0..17).map(field).collect();
        fields[8].name = "SV_Position".into();
        fields[8].kind = 3;
        let mut reads = fields[..16].to_vec();
        reads.remove(8);
        reads[3].usage = 1;
        reads[3].name.make_ascii_lowercase();
        let mask = mesh_fields(&fields, &[], &reads).unwrap();
        assert_eq!(mask, (0..17).map(|i| i < 16).collect::<Vec<_>>());
        assert_eq!(
            mesh_output_bytes(&fields[..16], &[], 128, 128),
            MESH_OUTPUT_LIMIT
        );
        assert!(mesh_output_bytes(&fields, &[], 128, 128) > MESH_OUTPUT_LIMIT);
        assert!(mesh_output_bytes(&fields[..16], &[field(0)], 128, 1) > MESH_OUTPUT_LIMIT);
        let depth = mesh_fields(&fields, &[], &[]).unwrap();
        assert_eq!(depth.iter().filter(|&&k| k).count(), 1);
        assert!(depth[8]);
        for bad in [
            SigElement {
                cols: 3,
                ..field(2)
            },
            SigElement {
                row: Some(5),
                ..field(2)
            },
            SigElement {
                comp: 5,
                ..field(2)
            },
            field(18),
        ] {
            assert!(mesh_fields(&fields, &[], &[bad]).is_err());
        }
        assert!(mesh_fields(&fields, &[], &[field(1), field(1)]).is_err());
        assert!(mesh_fields(&[field(2), field(2)], &[], &[field(2)]).is_err());
    }

    #[test]
    fn primitive_producer_survives_vertex_compaction() {
        let mut s = Shader::new(false);
        s.mesh = Some(super::super::shader::Mesh {
            max_vertices: 128,
            max_primitives: 128,
            topology: 2,
        });
        s.outputs = (0..17).map(field).collect();
        s.outputs[8].name = "SV_Position".into();
        s.outputs[8].kind = 3;
        let material = SigElement {
            name: "MATERIAL".into(),
            interp: 1,
            ..field(0)
        };
        s.prims.push(material.clone());
        assert!(mesh_output_bytes(&s.outputs, &s.prims, 128, 128) > MESH_OUTPUT_LIMIT);
        let mut read = material.clone();
        read.name.make_ascii_lowercase();
        read.row = Some(18);
        read.interp = 0; // ISG1 does not describe interpolation.
        scoped(Link::Mesh(vec![field(2), read.clone()]), || apply(&mut s)).unwrap();
        assert_eq!(s.outputs.len(), 2);
        assert!(matches(&s.outputs[0], &field(2)));
        assert_eq!(s.outputs[1].kind, 3);
        assert_eq!(s.prims.len(), 1);
        assert_eq!((s.prims[0].row, s.prims[0].interp), (Some(0), 1));
        assert_eq!(mesh_output_bytes(&s.outputs, &s.prims, 128, 128), 6144);

        let reject = |s: &mut Shader, inputs| {
            assert!(scoped(Link::Mesh(inputs), || apply(s)).is_err());
        };
        reject(&mut s, vec![read.clone(), read.clone()]);
        reject(&mut s, vec![SigElement { comp: 5, ..read.clone() }]);
        s.outputs.push(material);
        reject(&mut s, vec![read.clone()]);
        s.outputs.pop();
        s.prims[0].interp = 2;
        reject(&mut s, vec![read]);
    }

    #[test]
    fn link_state_is_nested_and_thread_local() {
        scoped(Link::Pixel, || {
            std::thread::spawn(|| REQUEST.with_borrow(|r| assert!(r.is_none())))
                .join()
                .unwrap();
            let failed = scoped(Link::Mesh(vec![]), || apply(&mut Shader::new(true)));
            assert!(failed.is_err());
            let mut s = Shader::new(true);
            s.inputs = vec![
                SigElement {
                    usage: 0,
                    ..field(0)
                },
                SigElement {
                    usage: 0,
                    interp: 6,
                    ..field(1)
                },
                field(2),
            ];
            apply(&mut s).unwrap();
            assert_eq!(s.inputs.iter().map(|e| e.index).collect::<Vec<_>>(), [1, 2]);
        });
        REQUEST.with_borrow(|r| assert!(r.is_none()));
    }

    #[test]
    fn malformed_signatures_do_not_become_depth_only() {
        use super::super::container;
        for data in [&[][..], &[255; 8], &[1, 0, 0, 0, 8, 0, 0, 0]] {
            let b = container::build(&[(b"ISG1", data)]);
            let c = Container::parse(&b).unwrap();
            assert!(fields(&c, FourCC::ISG1).is_err());
            assert!(needs_link(&b).is_err());
        }
    }
}
