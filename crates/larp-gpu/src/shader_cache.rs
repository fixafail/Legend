//! Translated shaders kept on disk (decision 0003): under the configured
//! cache folder, keyed by the container's content, by the translator
//! that translated it (the BLAKE3 of its sources and settings, [`build`]),
//! and by the rules by hash that apply to the container's program
//! (`larp_shader::emit::rules_for`), so a changed translator never serves
//! an old translation, one that did not change keeps its translations
//! through a rebuild, and a rule by hash edited, added or removed translates
//! again only the programs it applies to. Entries go through
//! `larp-pipeline`'s content-addressed cache, which writes them
//! atomically; an entry that does not read back is translated again.
//!
//! The entry is our own encoding of [`HostShader`]: a field added to it
//! must be added to `encode` and `decode` too (entries of older builds
//! are ignored anyway).

use std::path::PathBuf;
use std::sync::OnceLock;
use std::sync::atomic::{AtomicU64, Ordering};

use larp_pipeline::{Cache, CacheKey};
use larp_shader::emit::{HostShader, StaticSampler, UserData};
use larp_shader::resource::RootIndexedView;
use larp_shader::{HwStage, RootType};

static CACHE: OnceLock<Cache> = OnceLock::new();
static HITS: AtomicU64 = AtomicU64::new(0);
static MISSES: AtomicU64 = AtomicU64::new(0);

/// Keeps translated shaders in `dir` from now on.
pub fn use_shader_cache(dir: PathBuf) {
    match Cache::open(dir) {
        Ok(cache) => {
            let _ = CACHE.set(cache);
        }
        Err(e) => tracing::warn!(error = %e, "shader cache: cannot be opened, every shader is translated afresh"),
    }
}

/// Shaders found in the cache and translated since the start.
pub(crate) fn counts() -> (u64, u64) {
    (HITS.load(Ordering::Relaxed), MISSES.load(Ordering::Relaxed))
}

/// What identifies this translator: the BLAKE3 of its sources
/// (`larp_shader::sources`: the rules by hash are not among them, each
/// program's key takes its own, [`cached`]), of this file (the entries' encoding), of
/// and of the translation settings it runs with (the loop limit, the view heap's null slot and the
/// end of the title's slots there, the clean-up passes, and every
/// `LARP_` switch a translation reads, `larp_shader::SWITCHES`).
fn build() -> &'static [u8; 32] {
    static BUILD: OnceLock<[u8; 32]> = OnceLock::new();
    BUILD.get_or_init(|| {
        let limit = larp_shader::emit::loop_limit();
        if limit != larp_shader::emit::DEFAULT_LOOP_LIMIT {
            tracing::info!(
                limit,
                "LARP_SHADER_LOOP_LIMIT: translated loops stop sooner"
            );
        }
        let mut hash = blake3::Hasher::new();
        for source in larp_shader::sources().iter().copied().chain([include_str!("shader_cache.rs")]) {
            hash.update(&(source.len() as u64).to_le_bytes());
            hash.update(source.as_bytes());
        }
        hash.update(&limit.to_le_bytes());
        // So are the view heap's null slot (it differs by host GPU) and the
        // null slot that ends the title's slots there (it follows from the
        // host's own regions, `descriptor/host.rs`): a translation cached
        // with another clamp must not be served.
        crate::descriptor::host::probe_view_limit();
        hash.update(&larp_shader::emit::view_heap_limit().to_le_bytes());
        hash.update(&larp_shader::emit::view_title_limit().to_le_bytes());
        // And whether the host runs waves of 32 (wave64 programs are made
        // for them then): known once the host is made, as it is now.
        hash.update(&[u8::from(larp_shader::emit::host_uses_wave32())]);
        hash.update(&larp_shader::emit::host_float_bits().to_le_bytes());
        // And how 16-bit results are narrowed, which the host's probe
        // decides (`larp_shader::emit::NativeNarrow`).
        hash.update(&[larp_shader::emit::native_narrow() as u8]);
        // And whether the host is NVIDIA's, whose graphics stages read user
        // data at rows the driver cannot know (`larp_shader::emit::USER_ZERO`).
        hash.update(&[u8::from(larp_shader::emit::host_nvidia())]);
        // And the effective Windows AMD descriptor-heap workarounds
        // (`LARP_HEAP_FIRST_LANE`, `LARP_HEAP_NONUNIFORM`), whose defaults
        // depend on host vendor/generation as well as the environment.
        hash.update(&[u8::from(larp_shader::emit::heap_first_lane())]);
        let nu = larp_shader::emit::heap_nonuniform_programs();
        hash.update(&(nu.len() as u64).to_le_bytes());
        for program in nu {
            hash.update(&program.to_le_bytes());
        }
        // So are the switches a translation reads: without them here a
        // run with a translator switch set is served the translations an
        // earlier run of the same executable cached with the switch unset.
        for name in larp_shader::SWITCHES {
            hash.update(name.as_bytes());
            hash.update(b"=");
            if let Some(value) = larp_shader::switch_value(name) {
                hash.update(value.as_encoded_bytes());
            }
            hash.update(&[0]);
        }
        // And which clean-up passes ran over the translated code.
        hash.update(&larp_shader::emit::shader_opt().to_le_bytes());
        *hash.finalize().as_bytes()
    })
}

/// The translation of a console shader container, from the cache when
/// there is one.
pub(crate) fn host_shader(container: &[u8]) -> Result<HostShader, String> {
    let translate = |c: &[u8]| larp_shader::emit::translate(c).map_err(|e| e.to_string());
    translation(container, "shader.dxil", translate)
}

/// The quad mask variant of a pixel program's translation
/// (`larp_shader::emit::translate_quad_masked`), from the cache when there
/// is one: an entry of its own, beside the program's translation.
pub(crate) fn host_shader_quad_masked(container: &[u8]) -> Result<HostShader, String> {
    let translate = |c: &[u8]| larp_shader::emit::translate_quad_masked(c).map_err(|e| e.to_string());
    translation(container, "shader-quad-mask.dxil", translate)
}

/// The direct variant of a compute program's translation
/// (`larp_shader::emit::translate_direct`, `crate::direct`), from the cache when there is one:
/// an entry of its own beside the program's translation, one for each of its two forms.
pub(crate) fn host_shader_direct(container: &[u8], verify: bool) -> Result<HostShader, String> {
    let name = if verify { "shader-direct-verify.dxil" } else { "shader-direct.dxil" };
    translation(container, name, |c| larp_shader::emit::translate_direct(c, verify).map_err(|e| e.to_string()))
}

/// The pixel variant is independent of its producer. The mesh code depends
/// on the exact consumer, including its quad variant and translator rules.
pub(crate) fn linked_pixel(container: &[u8], quad: bool) -> Result<HostShader, String> {
    let name = if quad { "mesh-pixel-quad.dxil" } else { "mesh-pixel.dxil" };
    translation(container, name, |c| {
        larp_shader::emit::mesh_link::pixel(c, quad).map_err(|e| e.to_string())
    })
}

fn mesh_rules(rules: &[u8; 32], pixel: Option<&[u8]>) -> [u8; 32] {
    let mut hash = blake3::Hasher::new();
    hash.update(rules);
    hash.update(&[u8::from(pixel.is_some())]);
    if let Some(ps) = pixel {
        hash.update(ps);
    }
    *hash.finalize().as_bytes()
}

pub(crate) fn linked_mesh(container: &[u8], pixel: Option<&[u8]>) -> Result<HostShader, String> {
    let translate = |c: &[u8]| {
        larp_shader::emit::mesh_link::mesh(c, pixel).map_err(|e| e.to_string())
    };
    let Some(cache) = CACHE.get() else { return translate(container) };
    cached(
        cache,
        "mesh-linked.dxil",
        build(),
        larp_shader::emit::host_uses_wave32(),
        larp_shader::emit::differs_by_diagnostics(container),
        &mesh_rules(&larp_shader::emit::rules_for(container), pixel),
        container,
        translate,
    )
}

fn translation(
    container: &[u8],
    id: &'static str,
    translate: impl Fn(&[u8]) -> Result<HostShader, String> + Send + Sync,
) -> Result<HostShader, String> {
    match CACHE.get() {
        Some(cache) => cached(
            cache,
            id,
            build(),
            larp_shader::emit::host_uses_wave32(),
            larp_shader::emit::differs_by_diagnostics(container),
            &larp_shader::emit::rules_for(container),
            container,
            translate,
        ),
        None => translate(container),
    }
}

// Version 2 separates 32-lane hosts. The build hash includes this entire
// file, so an encoding change gets a separate namespace too.
const CACHE_VERSION: u32 = 2;

/// The key's bytes before the container: the build, the host wave mode, the
/// diagnostics mark and the rules.
const KEYED: usize = 32 + 1 + 1 + 32;

/// `diagnostics`: whether this build's translation of the container is one a
/// build without the diagnostics feature does not make
/// (`larp_shader::emit::differs_by_diagnostics`). Only those entries are
/// kept apart: every other translation is the same in both builds, which
/// share them. `rules`: the digest of the rules by hash that apply to the
/// container's program (`larp_shader::emit::rules_for`).
fn cached(
    cache: &Cache,
    id: &'static str,
    build: &[u8; 32],
    wave32: bool,
    diagnostics: bool,
    rules: &[u8; 32],
    container: &[u8],
    translate: impl Fn(&[u8]) -> Result<HostShader, String> + Send + Sync,
) -> Result<HostShader, String> {
    let input = [&build[..], &[u8::from(wave32)], &[u8::from(diagnostics)], &rules[..], container].concat();
    debug_assert_eq!(input.len(), KEYED + container.len());
    let key = CacheKey::for_version(id, CACHE_VERSION, &input);
    cache.get_validated(
        &key,
        |bytes| {
            let shader = decode(&key, bytes)?;
            HITS.fetch_add(1, Ordering::Relaxed);
            Some(shader)
        },
        || {
            let shader = translate(container)?;
            MISSES.fetch_add(1, Ordering::Relaxed);
            let _zone = larp_tracy::zone!("shader cache: encode");
            let bytes = encode(&key, &shader);
            Ok((shader, bytes))
        },
    )
}

// Razor cc9017b / skuza-oss/vodka (GPL-3.0-or-later). This detects
// corruption and cross-key copies. The conversion key is public.
const MAGIC: &[u8; 4] = b"VSH2";

fn entry_digest(key: &CacheKey, body: &[u8]) -> blake3::Hash {
    let mut hash = blake3::Hasher::new();
    hash.update(key.as_bytes());
    hash.update(body);
    hash.finalize()
}

const STAGES: [HwStage; 8] = [
    HwStage::Ls,
    HwStage::Hs,
    HwStage::Es,
    HwStage::Gs,
    HwStage::Vs,
    HwStage::Ps,
    HwStage::Ms,
    HwStage::Cs,
];

fn root_code(r: RootType) -> u32 {
    match r {
        RootType::Constants => 0,
        RootType::Descriptor => 1,
        RootType::Table => 2,
        RootType::ImmediateSampler => 3,
        RootType::ResourceHeap => 4,
        RootType::SamplerHeap => 5,
        RootType::Other(x) => 6 + x,
    }
}

fn root_type(code: u32) -> RootType {
    match code {
        0 => RootType::Constants,
        1 => RootType::Descriptor,
        2 => RootType::Table,
        3 => RootType::ImmediateSampler,
        4 => RootType::ResourceHeap,
        5 => RootType::SamplerHeap,
        x => RootType::Other(x - 6),
    }
}

/// Little-endian words and length-prefixed lists.
fn encode(key: &CacheKey, s: &HostShader) -> Vec<u8> {
    let mut out = MAGIC.to_vec();
    let word = |out: &mut Vec<u8>, v: u32| out.extend(v.to_le_bytes());
    let stage = STAGES.iter().position(|&x| x == s.stage).unwrap_or(0) as u32;
    word(&mut out, stage);
    word(&mut out, s.dxil.len() as u32);
    out.extend(&s.dxil);
    word(&mut out, s.user_data.len() as u32);
    for u in &s.user_data {
        for v in [u.index, u32::from(u.slot), root_code(u.root), u.dword] {
            word(&mut out, v);
        }
    }
    word(&mut out, s.samplers.len() as u32);
    for sampler in &s.samplers {
        for &v in sampler {
            word(&mut out, v);
        }
    }
    word(&mut out, s.static_samplers.len() as u32);
    for t in &s.static_samplers {
        let [u, v, w] = t.address;
        let words = [
            t.filter,
            u,
            v,
            w,
            t.mip_lod_bias.to_bits(),
            t.max_anisotropy,
            t.comparison,
            t.border,
            t.min_lod.to_bits(),
            t.max_lod.to_bits(),
        ];
        for v in words {
            word(&mut out, v);
        }
    }
    for slots in [&s.root_cbvs, &s.root_srvs, &s.root_uavs] {
        word(&mut out, slots.len() as u32);
        out.extend(slots);
    }
    word(&mut out, s.root_indexed_views.len() as u32);
    for view in &s.root_indexed_views {
        for value in [
            u32::from(view.table_slot),
            u32::from(view.constant_slot),
            view.constant_dword,
            view.byte_offset,
            u32::from(view.shift),
        ] {
            word(&mut out, value);
        }
    }
    word(&mut out, s.half_views.len() as u32);
    for &(slot, dword) in &s.half_views {
        word(&mut out, u32::from(slot));
        word(&mut out, dword);
    }
    word(&mut out, s.half_accesses);
    for n in s.lds_meetings {
        word(&mut out, n);
    }
    word(&mut out, s.constant_reads.len() as u32);
    for &(slot, dword, end, computed) in &s.constant_reads {
        for value in [u32::from(slot), dword, end, computed] {
            word(&mut out, value);
        }
    }
    word(&mut out, s.slot_views.len() as u32);
    for &(slot, entry) in &s.slot_views {
        word(&mut out, u32::from(slot));
        word(&mut out, entry);
    }
    word(&mut out, s.direct_views.len() as u32);
    for v in &s.direct_views {
        for value in [u32::from(v.slot), v.dword, v.end] {
            word(&mut out, value);
        }
    }
    let digest = entry_digest(key, &out);
    out.extend_from_slice(digest.as_bytes());
    out
}

fn decode(key: &CacheKey, bytes: &[u8]) -> Option<HostShader> {
    struct Reader<'a>(&'a [u8]);
    impl<'a> Reader<'a> {
        fn take(&mut self, n: usize) -> Option<&'a [u8]> {
            let (head, rest) = self.0.split_at_checked(n)?;
            self.0 = rest;
            Some(head)
        }
        fn word(&mut self) -> Option<u32> {
            Some(u32::from_le_bytes(self.take(4)?.try_into().ok()?))
        }
        fn list(&mut self) -> Option<Vec<u8>> {
            let n = self.word()? as usize;
            Some(self.take(n)?.to_vec())
        }
    }
    let (body, digest) = bytes.split_last_chunk::<{ blake3::OUT_LEN }>()?;
    let payload = body.strip_prefix(MAGIC)?;
    if entry_digest(key, body).as_bytes() != digest {
        return None;
    }
    let mut r = Reader(payload);
    let stage = *STAGES.get(r.word()? as usize)?;
    let dxil = r.list()?;
    let n = r.word()? as usize;
    let mut user_data = Vec::with_capacity(n.min(256));
    for _ in 0..n {
        user_data.push(UserData {
            index: r.word()?,
            slot: u8::try_from(r.word()?).ok()?,
            root: root_type(r.word()?),
            dword: r.word()?,
        });
    }
    let n = r.word()? as usize;
    let mut samplers = Vec::with_capacity(n.min(256));
    for _ in 0..n {
        samplers.push([r.word()?, r.word()?, r.word()?, r.word()?]);
    }
    let n = r.word()? as usize;
    let mut static_samplers = Vec::with_capacity(n.min(256));
    for _ in 0..n {
        static_samplers.push(StaticSampler {
            filter: r.word()?,
            address: [r.word()?, r.word()?, r.word()?],
            mip_lod_bias: f32::from_bits(r.word()?),
            max_anisotropy: r.word()?,
            comparison: r.word()?,
            border: r.word()?,
            min_lod: f32::from_bits(r.word()?),
            max_lod: f32::from_bits(r.word()?),
        });
    }
    let root_cbvs = r.list()?;
    let root_srvs = r.list()?;
    let root_uavs = r.list()?;
    let n = r.word()? as usize;
    let mut root_indexed_views = Vec::with_capacity(n.min(256));
    for _ in 0..n {
        root_indexed_views.push(RootIndexedView {
            table_slot: u8::try_from(r.word()?).ok()?,
            constant_slot: u8::try_from(r.word()?).ok()?,
            constant_dword: r.word()?,
            byte_offset: r.word()?,
            shift: u8::try_from(r.word()?).ok().filter(|&s| s < 32)?,
        });
    }
    let n = r.word()? as usize;
    let mut half_views = Vec::with_capacity(n.min(256));
    for _ in 0..n {
        half_views.push((u8::try_from(r.word()?).ok()?, r.word()?));
    }
    let half_accesses = r.word()?;
    let lds_meetings = [r.word()?, r.word()?];
    let n = r.word()? as usize;
    let mut constant_reads = Vec::with_capacity(n.min(256));
    for _ in 0..n {
        constant_reads.push((u8::try_from(r.word()?).ok()?, r.word()?, r.word()?, r.word()?));
    }
    let n = r.word()? as usize;
    let mut slot_views = Vec::with_capacity(n.min(256));
    for _ in 0..n {
        slot_views.push((u8::try_from(r.word()?).ok()?, r.word()?));
    }
    let n = r.word()? as usize;
    let mut direct_views = Vec::with_capacity(n.min(larp_shader::emit::direct::MOST_VIEWS));
    for _ in 0..n {
        let slot = u8::try_from(r.word()?).ok()?;
        direct_views.push(larp_shader::emit::DirectView { slot, dword: r.word()?, end: r.word()? });
    }
    r.0.is_empty().then_some(HostShader {
        stage,
        dxil,
        user_data,
        samplers,
        static_samplers,
        root_cbvs,
        root_srvs,
        root_uavs,
        root_indexed_views,
        half_views,
        half_accesses,
        lds_meetings,
        constant_reads,
        slot_views,
        direct_views,
    })
}

#[cfg(test)]
#[path = "../../larp-shader/tests/page_boundaries/dispatch.rs"]
mod page_boundary;

#[cfg(test)]
#[test]
#[ignore = "requires D3D12 with shader model 6.6"]
fn page_boundary_shader_cache_replays_dispatch() {
    use larp_shader::emit::{self, host::Host};

    let host = Host::new().expect("D3D12 host");
    let unique = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    let dir = std::env::temp_dir().join(format!("larp-shader-boundary-{}-{unique}", std::process::id()));
    let cache = Cache::open(&dir).expect("create empty shader cache");
    let lookup = |cache: &Cache, container: &[u8], translate: fn(&[u8]) -> Result<HostShader, String>| {
        let build = build();
        cached(
            cache,
            "shader.dxil",
            build,
            emit::host_uses_wave32(),
            emit::differs_by_diagnostics(container),
            &emit::rules_for(container),
            container,
            translate,
        )
        .expect("load shader translation")
    };

    let before = counts();
    page_boundary::resident_boundary_load(&host, |container| {
        lookup(&cache, container, |bytes| emit::translate(bytes).map_err(|e| e.to_string()))
    });
    assert_eq!(counts(), (before.0, before.1 + 1), "cold dispatch must translate");

    let cache = Cache::open(&dir).expect("reopen populated shader cache");
    page_boundary::resident_boundary_load(&host, |container| {
        lookup(&cache, container, |_| panic!("disk cache did not serve the translation"))
    });
    assert_eq!(counts(), (before.0 + 1, before.1 + 1), "warm dispatch must load from disk");
    std::fs::remove_dir_all(dir).expect("remove test shader cache");
}

#[cfg(test)]
fn fixture(tag: u8) -> HostShader {
    HostShader {
        stage: HwStage::Cs,
        dxil: vec![0x44, 0x58, 0x42, 0x43, tag],
        user_data: Vec::new(),
        samplers: Vec::new(),
        static_samplers: Vec::new(),
        root_cbvs: Vec::new(),
        root_srvs: Vec::new(),
        root_uavs: Vec::new(),
        root_indexed_views: Vec::new(),
        half_views: Vec::new(),
        half_accesses: 0,
        lds_meetings: [0, 0],
        constant_reads: Vec::new(),
        slot_views: Vec::new(),
        direct_views: Vec::new(),
    }
}

#[cfg(test)]
#[test]
fn scoped_rules_invalidation_preserves_unaffected_cache_entries() {
    use std::sync::atomic::AtomicUsize;

    let unique = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    let dir = std::env::temp_dir().join(format!("larp-shader-scoped-{}-{unique}", std::process::id()));
    let cache = Cache::open(&dir).expect("open scoped cache");

    let build_digest = [0xAAu8; 32];
    let containers: [&[u8]; 4] = [
        b"bucket-rayquery",
        b"bucket-alike",
        b"bucket-own-bits",
        b"bucket-plain",
    ];
    let base_rules: [[u8; 32]; 4] = [[1u8; 32], [2u8; 32], [3u8; 32], [0u8; 32]];

    let run_pass = |rules: &[[u8; 32]; 4]| -> usize {
        let misses = AtomicUsize::new(0);
        for (i, &c) in containers.iter().enumerate() {
            let tag = i as u8;
            let got = cached(&cache, "shader.dxil", &build_digest, true, false, &rules[i], c, |_| {
                misses.fetch_add(1, Ordering::Relaxed);
                Ok(fixture(tag))
            })
            .expect("cached lookup");
            assert_eq!(got.dxil, vec![0x44, 0x58, 0x42, 0x43, tag]);
        }
        misses.load(Ordering::Relaxed)
    };

    // Cold pass: all 4 entries miss.
    assert_eq!(run_pass(&base_rules), 4);
    // Warm pass: all 4 hit on disk.
    assert_eq!(run_pass(&base_rules), 0);

    // Independent change in each scoped bucket invalidates only that 1 entry; 3 remain warm.
    for bucket in 0..3 {
        let mut mutated = base_rules;
        mutated[bucket][0] ^= 0xFF;
        assert_eq!(run_pass(&mutated), 1, "bucket {bucket} flip must miss exactly 1 entry");
        // Immediate replay with the mutated rules is 100% warm again.
        assert_eq!(run_pass(&mutated), 0);
    }

    // Aux-only edit leaves both `build_digest` and `rules` unchanged: 0 misses.
    assert_eq!(run_pass(&base_rules), 0);
    std::fs::remove_dir_all(dir).expect("remove test scoped cache");
}

#[test]
fn an_entry_keeps_the_direct_views() {
    let key = CacheKey::for_version("shader.dxil", CACHE_VERSION, b"direct");
    let mut s = fixture(7);
    s.direct_views = vec![
        larp_shader::emit::DirectView { slot: 2, dword: 16, end: 48 },
        larp_shader::emit::DirectView { slot: 5, dword: 0, end: larp_shader::emit::direct::REACH },
    ];
    let bytes = encode(&key, &s);
    assert_eq!(decode(&key, &bytes), Some(s.clone()));
    s.direct_views.clear();
    assert_eq!(decode(&key, &encode(&key, &s)), Some(s), "and none");
}

#[test]
fn mesh_link_keys_distinguish_consumers_and_depth() {
    let rules = [0; 32];
    assert_ne!(mesh_rules(&rules, None), mesh_rules(&rules, Some(&[])));
    assert_ne!(mesh_rules(&rules, Some(b"ps")), mesh_rules(&rules, Some(b"quad")));
    assert_ne!(mesh_rules(&rules, Some(b"ps")), mesh_rules(&[1; 32], Some(b"ps")));
}

#[test]
fn validate_content_and_repair_under_a_single_flight() {
    use std::sync::atomic::AtomicUsize;
    use std::sync::Barrier;

    let unique = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    let dir = std::env::temp_dir().join(format!("larp-vsh2-{}-{unique}", std::process::id()));
    let cache = Cache::open(&dir).unwrap();
    let calls = AtomicUsize::new(0);
    let load = |tag: u8| {
        cached(&cache, "shader.dxil", &[4; 32], true, false, &[2; 32], &[tag], |_| {
            calls.fetch_add(1, Ordering::Relaxed);
            Ok(fixture(tag))
        }).unwrap().dxil
    };
    let entries = || {
        std::fs::read_dir(&dir).unwrap().flat_map(|d| {
            std::fs::read_dir(d.unwrap().path()).unwrap().map(|f| f.unwrap().path())
        }).collect::<Vec<_>>()
    };
    let first = load(1);
    let a = entries().pop().unwrap();
    let valid = std::fs::read(&a).unwrap();
    let mut bad = valid.clone();
    bad[12] ^= 1;
    std::fs::write(&a, bad).unwrap();
    let barrier = Barrier::new(8);
    std::thread::scope(|s| {
        for _ in 0..8 {
            s.spawn(|| {
                barrier.wait();
                assert_eq!(load(1), first);
            });
        }
    });
    assert_eq!(calls.load(Ordering::Relaxed), 2);
    assert_eq!(&valid[..4], b"VSH2");
    assert_eq!(std::fs::read(&a).unwrap(), valid);

    let second = load(2);
    let b = entries().into_iter().find(|p| *p != a).unwrap();
    std::fs::write(&b, &valid).unwrap();
    assert_eq!(load(2), second);
    assert_eq!(calls.load(Ordering::Relaxed), 4);
    let mut old = valid[..valid.len() - 32].to_vec();
    old[..4].copy_from_slice(b"VSH1");
    assert!(old.len() > 12);
    for broken in [&old[..], &valid[..valid.len() - 1], &valid[..0]] {
        std::fs::write(&a, broken).unwrap();
        assert_eq!(load(1), first);
        assert_eq!(std::fs::read(&a).unwrap(), valid);
    }
    assert_eq!(calls.load(Ordering::Relaxed), 7);
    std::fs::remove_file(&b).unwrap();
    std::fs::create_dir(&b).unwrap();
    assert_eq!(load(2), second);
    assert!(b.is_dir());
    assert_eq!(calls.load(Ordering::Relaxed), 8);
    std::fs::remove_dir(&b).unwrap();
    let failed = cached(&cache, "shader.dxil", &[4; 32], true, false, &[2; 32], &[2],
        |_| Err("translation failed".into()));
    assert_eq!(failed.err().as_deref(), Some("translation failed"));
    assert!(!b.exists());
    assert_eq!(load(2), second);
    assert_eq!(load(2), second);
    assert_eq!(calls.load(Ordering::Relaxed), 9);
    std::fs::remove_dir_all(dir).unwrap();
}
