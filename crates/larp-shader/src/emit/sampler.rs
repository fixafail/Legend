//! Immediate samplers: the console's four sampler words (the GPU's public
//! `SQ_IMG_SAMP_WORD0-3` layout) as a D3D12 static sampler.
//!
//! Word 0: address modes x, y, z (bits 0-8, 3 each), log2 of the maximum
//! anisotropy (9-11), comparison function (12-14), reduction (29-30: 0
//! filtering, 1 minimum, 2 maximum). Word 1: minimum and maximum LOD
//! (0-11, 12-23, unsigned 4.8). Word 2: LOD bias (0-13, signed 5.8),
//! magnification and minification filters (20-21, 22-23: point, linear,
//! anisotropic point, anisotropic linear), mip filter (26-27: none, point,
//! linear). Word 3: border colour (30-31: transparent black, opaque black,
//! opaque white, custom).
//!
//! Comparison is the sampling instruction's, not the sampler's: the console
//! encodes a comparison function in every sampler (D3D's default, less or
//! equal, when unused).

/// A static sampler in D3D12 terms; the integers are the `D3D12_FILTER`,
/// `D3D12_TEXTURE_ADDRESS_MODE`, `D3D12_COMPARISON_FUNC` and
/// `D3D12_STATIC_BORDER_COLOR` values.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct StaticSampler {
    pub filter: u32,
    /// U, V, W.
    pub address: [u32; 3],
    pub mip_lod_bias: f32,
    pub max_anisotropy: u32,
    pub comparison: u32,
    pub border: u32,
    pub min_lod: f32,
    pub max_lod: f32,
}

// The floats come from fixed-point fields: never NaN.
impl Eq for StaticSampler {}

/// The D3D12 fields that depend on the filter, shared by immediate
/// samplers and CreateSamplerX descriptors in the sampler heap.
pub struct SamplerFilter {
    pub filter: u32,
    pub max_anisotropy: u32,
    pub min_lod: f32,
    pub max_lod: f32,
}

impl SamplerFilter {
    /// RDNA 2 SQ_IMG_SAMP, words 0-2. The comparison bit comes from
    /// the operation. D3D12 encodes a single reduction mode in bits 8:7.
    pub fn decode(
        [mag, min, mip]: [u32; 3],
        mode: u32,
        ratio: u32,
        compare: bool,
        lod: [f32; 2],
    ) -> Self {
        let reduction = match (compare, mode) {
            (true, _) => 1,
            (false, 1) => 2,
            (false, 2) => 3,
            _ => 0,
        };
        // At 1x, ANISO_POINT on both axes is one point tap. D3D12's
        // anisotropic filter would also force linear mip filtering.
        let point_1x = mag == 2 && min == 2 && ratio == 1;
        let (base, max_anisotropy) = if !point_1x && (mag >= 2 || min >= 2) {
            (0x55, ratio.clamp(1, 16))
        } else {
            ((min & 1) << 4 | (mag & 1) << 2 | u32::from(mip == 2), 1)
        };
        // MIP_FILTER_NONE uses the view's base level, even for MinLOD > 0.
        let [min_lod, max_lod] = if mip == 0 { [0.0, 0.0] } else { lod };
        Self { filter: base | reduction << 7, max_anisotropy, min_lod, max_lod }
    }
}

impl StaticSampler {
    /// Decodes a non-comparison sampler.
    pub fn from_words(w: [u32; 4]) -> Self {
        Self::from_words_for(w, false)
    }

    /// Selects the sampler category required by the instruction.
    pub fn from_words_for(w: [u32; 4], compare: bool) -> Self {
        let bits = |word: u32, at: u32, n: u32| word >> at & ((1 << n) - 1);
        // wrap, mirror, clamp, mirror once; the half-border modes have no
        // D3D form and become their nearest.
        let address = |m: u32| [1, 2, 3, 5, 3, 5, 4, 5][m as usize];
        let (mag, min, mip) = (bits(w[2], 20, 2), bits(w[2], 22, 2), bits(w[2], 26, 2));
        let lod = |v: u32| v as f32 / 256.0;
        let f = SamplerFilter::decode(
            [mag, min, mip],
            bits(w[0], 29, 2),
            1 << bits(w[0], 9, 3).min(4),
            compare,
            [lod(bits(w[1], 0, 12)), lod(bits(w[1], 12, 12))],
        );
        StaticSampler {
            filter: f.filter,
            address: [0, 3, 6].map(|at| address(bits(w[0], at, 3))),
            mip_lod_bias: ((bits(w[2], 0, 14) << 18) as i32 >> 18) as f32 / 256.0,
            max_anisotropy: f.max_anisotropy,
            comparison: bits(w[0], 12, 3) + 1,
            // shortcut: a custom border colour (type 3, a table entry) becomes
            // transparent black; upgrade when a title uses one.
            border: bits(w[3], 30, 2) % 3,
            min_lod: f.min_lod,
            max_lod: f.max_lod,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn comparison_selects_the_whole_reduction_field() {
        for (mode, plain) in [(0, 0), (1, 0x100), (2, 0x180)] {
            for func in 0..8 {
                let w = [mode << 29 | func << 12, 0x00c0_0000, 0x0850_0000, 0];
                for compare in [false, true] {
                    let s = StaticSampler::from_words_for(w, compare);
                    let reduction = if compare { 0x80 } else { plain };
                    assert_eq!(s.filter, reduction | 0x15, "mode {mode}, compare {compare}");
                    assert_eq!(s.comparison, func + 1);
                }
            }
        }
    }
}
