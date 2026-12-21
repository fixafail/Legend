//! Samplers as the host describes them, from the console's sampler
//! description (`CreateSamplerX`), which names the hardware's sampler
//! fields. (Immediate samplers in shader code come decoded with the
//! translation.)

use windows::Win32::Graphics::Direct3D12::*;

use std::sync::atomic::{AtomicBool, Ordering};

static PLAIN_HEAP: AtomicBool = AtomicBool::new(false);

/// Set before creating any guest descriptors, and only for a build
/// whose comparison instructions all have immediate sampler sources.
/// Do not infer this from the samplers seen so far during a run.
pub fn set_plain_sampler_heap(plain: bool) {
    PLAIN_HEAP.store(plain, Ordering::Release);
}

#[cfg(feature = "diagnostics")]
fn note_category(compare: u32, required: bool) {
    use std::sync::atomic::AtomicU64;
    static PLAIN_WITH_TEST: AtomicU64 = AtomicU64::new(0);
    static COMPARE_WITHOUT_TEST: AtomicU64 = AtomicU64::new(0);
    let count = match (required, (2..=7).contains(&compare)) {
        (false, true) => &PLAIN_WITH_TEST,
        (true, false) => &COMPARE_WITHOUT_TEST,
        _ => return,
    };
    let descriptors = count.fetch_add(1, Ordering::Relaxed) + 1;
    if descriptors.is_power_of_two() {
        tracing::info!(descriptors, compare, required, "sampler heap: operation differs from comparison function heuristic");
    }
}

/// Secondary LOD bias in the sampler's signed 1.4 field. The title also
/// sends a NaN when resetting the upscaler. It must not reach D3D12.
fn secondary_bias(bits: u32) -> f32 {
    let f = f32::from_bits(bits);
    if !f.is_finite() {
        return 0.0;
    }
    (f * 16.0).trunc().clamp(-31.0, 31.0) / 16.0
}

static R24_SAMPLERS: [std::sync::atomic::AtomicU64; 3] = [const { std::sync::atomic::AtomicU64::new(0) };3];

pub(crate) fn r24_af() {
    let v=R24_SAMPLERS.each_ref().map(|n| n.load(Ordering::Relaxed));
    tracing::info!("R24 AF counters={v:?}");
}

/// The console's sampler description (27 words): flags, magnification,
/// minification, mip and depth filters, filter mode, three address modes,
/// minimum and maximum LOD, LOD bias, secondary bias, anisotropy, its bias
/// and threshold, comparison, border color, then tuning words.
pub(crate) fn console(words: &[u32; 27]) -> D3D12_SAMPLER_DESC {
    let mut desc = console_for(words, PLAIN_HEAP.load(Ordering::Acquire).then_some(false));
    static AF16: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    let on = *AF16.get_or_init(|| larp_core::switch::on("LARP_DYNAMIC_AF16"));
    let mut candidate = desc;
    enhance_anisotropy(words, &mut candidate);
    R24_SAMPLERS[0].fetch_add(1, Ordering::Relaxed);
    if candidate.MaxAnisotropy != desc.MaxAnisotropy {
        R24_SAMPLERS[1].fetch_add(1, Ordering::Relaxed);
        if on {
            R24_SAMPLERS[2].fetch_add(1, Ordering::Relaxed);
            desc = candidate;
        }
    }
    desc
}

// Dynamic console heap only. A descriptor says nothing about a texture's
// purpose. Never convert linear, comparison or min/max filters. Skip single
// levels, malformed ratios and the console's single-tap point special case.
fn enhance_anisotropy(words: &[u32; 27], desc: &mut D3D12_SAMPLER_DESC) {
    if desc.Filter == D3D12_FILTER_ANISOTROPIC
        && words[1] <= 3 && words[2] <= 3
        && matches!(words[3], 1 | 2)
        && words[5] == 0
        && matches!(words[13], 1 | 2 | 4 | 8)
        && desc.MaxAnisotropy == words[13]
        && desc.MinLOD.is_finite()
        && desc.MaxLOD.is_finite()
        && desc.MaxLOD > desc.MinLOD
    {
        desc.MaxAnisotropy = 16;
    }
}

fn console_for(words: &[u32; 27], comparison: Option<bool>) -> D3D12_SAMPLER_DESC {
    let f = |i: usize| f32::from_bits(words[i]);
    let bias = f(11) + secondary_bias(words[12]);
    let mode = words[5];
    let compare = words[16];
    // Unclassified builds retain the original fallback. The console
    // encodes a comparison function even on plain samplers.
    let required = comparison.unwrap_or(!matches!(mode, 1 | 2) && (2..=7).contains(&compare));
    #[cfg(feature = "diagnostics")]
    if comparison.is_some() {
        note_category(compare, required);
    }
    let filter = larp_shader::emit::SamplerFilter::decode(
        [words[1], words[2], words[3]],
        mode,
        words[13],
        required,
        [f(9), f(10)],
    );
    D3D12_SAMPLER_DESC {
        Filter: D3D12_FILTER(filter.filter as i32),
        AddressU: D3D12_TEXTURE_ADDRESS_MODE(words[6] as i32),
        AddressV: D3D12_TEXTURE_ADDRESS_MODE(words[7] as i32),
        AddressW: D3D12_TEXTURE_ADDRESS_MODE(words[8] as i32),
        // D3D12 exposes one bias per sampler, independent of the bound view.
        MipLODBias: if bias.is_finite() { bias.clamp(-16.0, 15.99) } else { 0.0 },
        MaxAnisotropy: filter.max_anisotropy,
        ComparisonFunc: D3D12_COMPARISON_FUNC(compare.max(1) as i32),
        BorderColor: [f(17), f(18), f(19), f(20)],
        MinLOD: filter.min_lod,
        MaxLOD: filter.max_lod,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn point_1x() -> [u32; 27] {
        let mut words = [0; 27];
        words[1..5].copy_from_slice(&[2, 2, 1, 1]);
        words[6..9].fill(1);
        words[10] = 12.0_f32.to_bits();
        words[13] = 1;
        words[16] = 1;
        words
    }

    #[test]
    fn immediate_and_dynamic_sampler_filters_match_by_instruction() {
        use larp_shader::emit::StaticSampler;
        let mut words = point_1x();
        words[9] = 2.0_f32.to_bits();
        for mag in 0..4 {
            for min in 0..4 {
                for mip in 0..3 {
                    for mode in 0..3 {
                        for log_ratio in 0..=4 {
                            for func in 0..8 {
                                words[1..4].copy_from_slice(&[mag, min, mip]);
                                words[5] = mode;
                                words[13] = 1 << log_ratio;
                                words[16] = func + 1;
                                let raw = [
                                    mode << 29 | func << 12 | log_ratio << 9,
                                    0x00c0_0200,
                                    mip << 26 | min << 22 | mag << 20,
                                    0,
                                ];
                                for compare in [false, true] {
                                    let s = StaticSampler::from_words_for(raw, compare);
                                    let d = console_for(&words, Some(compare));
                                    assert_eq!(s.filter, d.Filter.0 as u32, "{raw:x?}, {compare}");
                                    assert_eq!(s.comparison, d.ComparisonFunc.0 as u32);
                                    assert_eq!(s.max_anisotropy, d.MaxAnisotropy);
                                    assert_eq!((s.min_lod, s.max_lod), (d.MinLOD, d.MaxLOD));
                                    assert_eq!((s.min_lod, s.max_lod), if mip == 0 { (0.0, 0.0) } else { (2.0, 12.0) });
                                    assert_eq!(d.Filter.0 & 0x180 == 0x80, compare);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn plain_sampler_heap_ignores_the_default_compare_function() {
        let mut w = point_1x();
        w[16] = D3D12_COMPARISON_FUNC_LESS_EQUAL.0 as u32;
        assert_eq!(console_for(&w, None).Filter, D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT);
        assert_eq!(console_for(&w, Some(false)).Filter, D3D12_FILTER_MIN_MAG_MIP_POINT);
        w[16] = D3D12_COMPARISON_FUNC_ALWAYS.0 as u32;
        assert_eq!(console_for(&w, Some(true)).Filter, D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT);
    }

    #[test]
    fn secondary_bias_truncates_magnitude_before_applying_the_sign() {
        for (input, expected) in [
            (-1.580_f32, -1.5625),
            (-1.778, -1.75),
            (-2.58, -1.9375),
            (3.0, 1.9375),
            (1.580, 1.5625),
            (0.0625, 0.0625),
            (-0.0624, 0.0),
            (f32::MAX, 1.9375),
        ] {
            assert_eq!(secondary_bias(input.to_bits()), expected);
        }
    }

    #[test]
    fn inactive_and_nonfinite_secondary_bias_leave_the_primary_intact() {
        let mut words = point_1x();
        words[11] = (-0.5_f32).to_bits();
        for bits in [0, 0x7fc0_0000, f32::INFINITY.to_bits(), f32::NEG_INFINITY.to_bits()] {
            words[12] = bits;
            assert_eq!(secondary_bias(bits), 0.0);
            assert_eq!(console(&words).MipLODBias, -0.5);
        }
    }

    #[test]
    fn valid_sampler_bias_is_exact_and_invalid_bias_does_not_reach_d3d12() {
        let mut words = point_1x();
        for (primary, secondary, expected) in [
            (f32::NAN, 1.0_f32, 0.0_f32),
            (f32::INFINITY, 0.0, 0.0),
            (f32::NEG_INFINITY, -0.5, 0.0),
            (-16.0, -0.0625, -16.0),
            (15.9375, 0.0625, 15.99),
            (15.99, 0.0, 15.99),
            (f32::MAX, 1.25, 15.99),
            (-f32::MAX, -1.25, -16.0),
            (-0.25, 0.125, -0.125),
        ] {
            words[11] = primary.to_bits();
            words[12] = secondary.to_bits();
            assert_eq!(console(&words).MipLODBias.to_bits(), expected.to_bits());
        }
    }

    #[test]
    fn only_the_secondary_bias_is_quantized() {
        let mut words = point_1x();
        words[11] = (-0.5_f32).to_bits();
        words[12] = (-1.580_f32).to_bits();
        assert_eq!(console(&words).MipLODBias, -2.0625);
        words[11] = 0.03125_f32.to_bits();
        assert_eq!(console(&words).MipLODBias, -1.53125);
    }

    #[test]
    fn one_tap_point_preserves_the_requested_mip_filter() {
        let mut words = point_1x();
        let desc = console(&words);
        assert_eq!(desc.Filter, D3D12_FILTER_MIN_MAG_MIP_POINT);
        assert_eq!(
            (desc.MinLOD, desc.MaxLOD, desc.MaxAnisotropy),
            (0.0, 12.0, 1)
        );
        words[3] = 2;
        assert_eq!(
            console(&words).Filter,
            D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR
        );
    }

    #[test]
    fn one_tap_point_keeps_comparison_and_reduction() {
        let mut words = point_1x();
        words[16] = D3D12_COMPARISON_FUNC_LESS_EQUAL.0 as u32;
        assert_eq!(
            console(&words).Filter,
            D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT
        );
        words[5] = 1;
        assert_eq!(
            console(&words).Filter,
            D3D12_FILTER_MINIMUM_MIN_MAG_MIP_POINT
        );
        words[5] = 2;
        assert_eq!(
            console(&words).Filter,
            D3D12_FILTER_MAXIMUM_MIN_MAG_MIP_POINT
        );
    }

    #[test]
    fn af16_preserves_filter_classes_and_all_fields_except_the_dynamic_ratio() {
        let mut raised = [false; 4];
        for (i, ratio) in [1, 2, 4, 8, 16, 0, 3].into_iter().enumerate() {
            for xy in [0, 1, 2, 3] {
                for mip in [0, 1, 2] {
                    for mode in [0, 1, 2] {
                        for compare in [false, true] {
                            let mut words = point_1x();
                            words[1..3].fill(xy);
                            words[3] = mip;
                            words[5] = mode;
                            words[11] = (-0.75f32).to_bits();
                            words[13] = ratio;
                            let mut expected = console_for(&words, Some(compare));
                            let mut got = expected;
                            enhance_anisotropy(&words, &mut got);
                            if i < 4 && (xy == 3 || (xy == 2 && ratio > 1)) && !compare && mode == 0 && mip > 0 {
                                expected.MaxAnisotropy = 16;
                                raised[i] = true;
                            }
                            assert_eq!(got, expected);
                        }
                    }
                }
            }
        }
        assert!(raised.into_iter().all(|v| v));
        for hi in [0.0, -1.0, f32::NAN, f32::INFINITY] {
            let mut words = point_1x();
            words[1..3].fill(3);
            words[13] = 4;
            words[10] = hi.to_bits();
            let mut got = console_for(&words, Some(false));
            enhance_anisotropy(&words, &mut got);
            assert_eq!(got.MaxAnisotropy, 4);
        }
    }

    #[test]
    fn anisotropic_linear_and_multiple_taps_keep_anisotropy() {
        for (xy, ratio) in [(3, 1), (3, 4), (3, 16), (2, 4)] {
            let mut words = point_1x();
            words[1..3].fill(xy);
            words[3] = 2;
            words[13] = ratio;
            let desc = console_for(&words, None);
            assert_eq!(desc.Filter, D3D12_FILTER_ANISOTROPIC);
            assert_eq!(desc.MaxAnisotropy, ratio);
        }
    }
}
