//! Our own compiled shaders in place of the translator's output, chosen by
//! the title program's hash (the binding contract: `shaders/replace/README.md`).
//!
//! The folder ([`folder`]) is `LARP_SHADER_REPLACE=<folder>` when that is
//! set, else the first that exists of `shader-replace` in the executable's
//! folder (a distribution's layout), then the build tree's
//! `target\shader-replace`, where the build compiles the replacements
//! ([`candidates`] lists them). The folder taken is logged, with any other set
//! that exists beside it, so a package's older shaders shadowing a local build
//! are visible instead of inferred (#2918).
//! `larp run` and `translate` stop at their start, with the folders
//! they looked for, when none is found or it cannot be read ([`open`]):
//! the programs the layer runs are those with their replacements.
//!
//! The folder holds `<hash>.<stage>.dxil`: the 16 hex digits the layer
//! prints for a program, and `vertex`, `pixel`, `compute` or `mesh`. Only
//! the code is replaced: the translation still runs (or comes from the
//! shader cache, which therefore never holds a replacement) and its
//! [`HostShader`] is kept, its `dxil` swapped for the file's bytes. So a
//! replacement binds a subset of what the translation binds; that is
//! checked against the container's `PSV0` at the program's first use.
//!
//! The folder is read once per process, at [`open`]; every file is checked
//! then and a file that is not a usable container is refused with one
//! line. A refused file, or a replacement whose bindings the host does not
//! declare, leaves the translation in place, as does one whose program uses
//! native 16-bit types (`float16_t`, `SFI0`) on a host device without native
//! 16-bit shader operations ([`device_refusal`]).
//!
//! Beside a container, `<hash>.<stage>.views` declares the structure views
//! the replacement traces with ray queries ([`View`]): what the translation
//! of a program in `sites::TABLE` declares when its walk is substituted, for
//! a program whose walk is not. [`apply`] adds them to the translation's
//! interface. A view declared with `positions` also has its top level's
//! instance array and the pool of the triangles' positions (`crate::rt`) and
//! the counters (`u252`) bound, for the replacement's position reads. A
//! `heap` line says the replacement also traces structures it picks from the
//! view heap by index, which the layer shows in their slots (`crate::rt`
//! "heap slots").
//!
//! The seven programs of the ray-traced local shadows above Low
//! ([`SHADOW_ATLAS_REPLACEMENTS`]) read and write one shadow-mask atlas with the two
//! translated writers of it (`larp_shader::emit::ShadowAtlasForm`), so all nine must speak
//! one layout. Each of the seven is built in three forms from one source: the folder's own
//! (the console's encoding), `atlas/` (`LARP_SHADOW_ATLAS_LAYOUT`) and `lamp/`
//! (`LARP_LAMP_SHADOW_FIX`, on top of it), each with its `heap-2097152/`. [`open`] settles the
//! form for the run ([`effective_form`]): the one the switches ask for when all seven have it
//! (and its wide variant), else the next one down, at last the console's, which is the
//! title's encoding and what the translation of the seven speaks too. The translator is told
//! (`set_shadow_atlas_form`), so that its two writers take the same form, and the form is part
//! of [`identity`].
//!
//! A program that does not translate has no interface to take. Its
//! replacement comes with `<hash>.<stage>.interface` ([`Interface`]): the
//! interface is made from the console's layout and that file
//! ([`without_translation`]).

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::OnceLock;
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};

use larp_shader::emit::sites::{RTAS_VIEWS, SLOT_RT_COUNTS, SLOT_RTAS, USER_RTAS, is_rtas_slot};
use larp_shader::emit::{
    HostShader, ROOT_CBV_SPACE, SHADOW_ATLAS_REPLACEMENTS, ShadowAtlasForm, SAMPLER_SPACE, SLOT_SHIFTS, SLOT_STRIDES, SLOT_TABLES, StaticSampler, USER_DATA_SPACE,
    USER_GROUP_BASE, UserData,
};
use larp_shader::{Container, DxilProgram, FourCC, HwStage, NativeProgram, ResourceType, RootType, ShaderKind};

/// The stages a replacement can be for, as the layer names them.
const STAGES: [(&str, ShaderKind); 4] = [
    ("vertex", ShaderKind::Vertex),
    ("pixel", ShaderKind::Pixel),
    ("compute", ShaderKind::Compute),
    ("mesh", ShaderKind::Mesh),
];

/// The layer's name of a translated program's stage.
pub fn stage_name(stage: HwStage) -> Option<&'static str> {
    match stage {
        HwStage::Vs => Some("vertex"),
        HwStage::Ps => Some("pixel"),
        HwStage::Cs => Some("compute"),
        HwStage::Ms => Some("mesh"),
        _ => None,
    }
}

/// A resource bound by register, as `PSV0` lists it.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct Binding {
    /// PSV resource type: 1 sampler, 2 CBV, 3 to 5 SRV (typed, raw,
    /// structured), 6 to 9 UAV (the same, and structured with a counter).
    kind: u32,
    space: u32,
    lower: u32,
    upper: u32,
    /// Whether the resource is a `RaytracingAccelerationStructure` (DXIL
    /// resource kind 16, in the records of `PSV0` version 1 and later; a raw
    /// SRV by its type).
    structure: bool,
}

/// DXIL's resource kind of a `RaytracingAccelerationStructure`.
const KIND_STRUCTURE: u32 = 16;

/// A structure view a replacement declares: the host top level bound at
/// `t<SLOT_RTAS + k> space1` is the one the title's view names that begins
/// at dword `dword` of the descriptor table at root parameter `slot`, as the
/// translation of a substituted walk declares it (`emit::sites`: root SRV
/// `SLOT_RTAS + k` and a user-data dword of kind `USER_RTAS + k` naming the
/// table and dword, which the shader does not read).
///
/// With `positions` (the word after the dword): also the root UAVs
/// `u<SLOT_INSTANCES + k> space1`, the instance array of that top level,
/// `u<SLOT_POOL> space1`, the pool of the bottom levels' copies of their
/// triangles' positions, and `u<SLOT_RT_COUNTS> space1`, the counters the
/// replacement adds to (`crate::rt::POSITION_COUNTS_AT`), all read only but
/// the counters.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct View {
    k: u8,
    slot: u8,
    dword: u32,
    positions: bool,
}

impl std::fmt::Display for Binding {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let (class, what) = match self.kind {
            4 if self.structure => ('t', "ray-tracing structure"),
            1 => ('s', "sampler"),
            2 => ('b', "constant buffer"),
            3 => ('t', "typed SRV"),
            4 => ('t', "raw SRV"),
            5 => ('t', "structured SRV"),
            6 => ('u', "typed UAV"),
            7 => ('u', "raw UAV"),
            8 => ('u', "structured UAV"),
            9 => ('u', "structured UAV with a counter"),
            _ => ('?', "resource of unknown type"),
        };
        write!(f, "{what} {class}{}", self.lower)?;
        if self.upper != self.lower {
            write!(f, "..{}", self.upper)?;
        }
        write!(f, " space{}", self.space)
    }
}

/// A compact key for the replacement filename's 16 hexadecimal digits.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
struct ReplacementHash(u64);

impl ReplacementHash {
    fn parse(hash: &str) -> Option<Self> {
        if hash.len() != 16 || !hash.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f')) {
            return None;
        }
        u64::from_str_radix(hash, 16).ok().map(Self)
    }
}

/// A usable file of the folder.
struct File {
    path: PathBuf,
    /// The container, its digest set if the file's did not match.
    bytes: Vec<u8>,
    /// Whether the file's digest was wrong (zero: compiled without
    /// validation) and was set.
    digest_set: bool,
    bindings: Vec<Binding>,
    /// Its program uses native 16-bit types ([`uses_native_16bit`]).
    native_16bit: bool,
    /// The structure views its `.views` file declares (none without one).
    views: Vec<View>,
    /// Its `.views` file has a `heap` line: it picks structures from the view heap.
    heap: bool,
    /// Its `.interface` file, for a program that does not translate.
    interface: Option<Interface>,
    /// Same program and interface compiled for the 2M-slot descriptor heap.
    wide: Option<Box<File>>,
    /// Sidecar `-Od` build for drivers whose compiler OOMs on the `-O3` binary.
    od: Option<Box<File>>,
    /// Same program compiled with its diagnostic counters (`LARP_RT_COUNTS`,
    /// `rt-counts/`): read, and used in its place, by a diagnostics build only.
    counted: Option<Box<File>>,
    /// Same program with the sun shadows' alpha test of cut-out surfaces
    /// (`sun-leaf/`, `-DLARP_SUN_LEAF_ALPHA=1`): read, and used in place of
    /// the plain file, where [`sun_leaf_alpha`] is on. Only the sun shadow
    /// traces have one.
    leaf: Option<Box<File>>,
    /// Same program in the layout form of the shadow atlas (`atlas/`), and in the lamp form
    /// (`lamp/`): only the seven programs of [`SHADOW_ATLAS_REPLACEMENTS`] have them. Each has
    /// its own `wide`.
    atlas: Option<Box<File>>,
    lamp: Option<Box<File>>,
}

impl File {
    /// The file in `form` of the shadow atlas: the form's variant where there is one, else
    /// this (the console's form, and every program that is not of the atlas).
    fn in_form(&self, form: ShadowAtlasForm) -> &File {
        match form {
            ShadowAtlasForm::Console => self,
            ShadowAtlasForm::Layout => self.atlas.as_deref().unwrap_or(self),
            ShadowAtlasForm::Lamp => self.lamp.as_deref().unwrap_or(self),
        }
    }
}

/// The usable files of the folder, or why the folder was not read.
static FOLDER: OnceLock<Result<HashMap<(ReplacementHash, &'static str), File>, String>> =
    OnceLock::new();

/// Programs replaced; files refused (when the folder was read, or at a
/// program's first use); files whose program does not translate.
static REPLACED: AtomicU64 = AtomicU64::new(0);
static REFUSED: AtomicU64 = AtomicU64::new(0);
static UNTRANSLATED: AtomicU64 = AtomicU64::new(0);
/// Programs replaced without a translation (an interface from the layout and the file).
static WITHOUT: AtomicU64 = AtomicU64::new(0);

/// What the folder [`open`] read holds, taken just before [`read`]: its path
/// and every file of it and of its variant folders, by name and bytes
/// ([`folder_identity`]).
static READ_IDENTITY: OnceLock<[u8; 32]> = OnceLock::new();

/// What identifies the replacements this run uses, for the pipelines' warm
/// manifest (`pipeline::manifest`): whether they are switched off, whether
/// and why the folder was not read, and what it holds ([`READ_IDENTITY`]).
pub(crate) fn identity() -> [u8; 32] {
    let mut hash = blake3::Hasher::new();
    hash.update(&[u8::from(switched_off())]);
    // Which of the sun shadow traces' two files is in use changes the programs the pipelines are made from.
    hash.update(&[u8::from(sun_leaf_alpha())]);
    // The control uses the translated program even when both sets of files are identical.
    hash.update(&[u8::from(extended_classifier())]);
    match FOLDER.get() {
        None => {
            hash.update(b"unopened");
        }
        Some(Err(why)) => {
            hash.update(b"unread");
            hash.update(why.as_bytes());
        }
        Some(Ok(_)) => {
            hash.update(b"read");
            hash.update(READ_IDENTITY.get().map_or(&[0u8; 32][..], |id| &id[..]));
        }
    }
    // The form the nine programs of the shadow atlas speak: the folder's files hold all three
    // forms, the switches and what is complete pick one.
    hash.update(format!("atlas {:?}", larp_shader::emit::shadow_atlas_form()).as_bytes());
    *hash.finalize().as_bytes()
}

/// The folder's path and its files and those of its variant folders
/// ([`attach_variants`]), each by its path in the folder and its bytes, in
/// sorted order; a file that does not read counts by its error's kind.
fn folder_identity(dir: &Path) -> [u8; 32] {
    let mut hash = blake3::Hasher::new();
    let mut part = |bytes: &[u8]| {
        hash.update(&(bytes.len() as u64).to_le_bytes());
        hash.update(bytes);
    };
    part(dir.as_os_str().as_encoded_bytes());
    for sub in [
        "",
        "heap-2097152",
        "nvidia-od",
        "nvidia-od/heap-2097152",
        "rt-counts",
        "rt-counts/heap-2097152",
        "sun-leaf",
        "sun-leaf/heap-2097152",
        "atlas",
        "atlas/heap-2097152",
        "lamp",
        "lamp/heap-2097152",
    ] {
        let at = if sub.is_empty() { dir.to_path_buf() } else { dir.join(sub) };
        let Ok(entries) = std::fs::read_dir(&at) else {
            part(format!("{sub}: none").as_bytes());
            continue;
        };
        let mut names: Vec<_> =
            entries.flatten().filter(|e| e.path().is_file()).map(|e| e.file_name()).collect();
        names.sort();
        part(format!("{sub}: {}", names.len()).as_bytes());
        for name in names {
            part(name.as_encoded_bytes());
            match std::fs::read(at.join(&name)) {
                Ok(bytes) => part(&bytes),
                Err(e) => part(format!("unreadable: {:?}", e.kind()).as_bytes()),
            }
        }
    }
    *hash.finalize().as_bytes()
}

/// The programs whose replacement in use picks structures from the view heap, by hash.
static HEAP: std::sync::Mutex<Vec<ReplacementHash>> = std::sync::Mutex::new(Vec::new());

/// What `<hash>.<stage>.interface` declares, one per line (`#` begins a comment):
/// - `user <index> group-base`: user-data dword `index` is the number of the first thread
///   group in x (`USER_GROUP_BASE`), which a dispatch in parts sets;
/// - `strides`: the root SRV `t<SLOT_STRIDES> space1`, the stride table of the view heap's
///   buffer views, which also has those views made ready for the dispatch;
/// - `sampler <n> <w0> <w1> <w2> <w3> [compare]`: the immediate sampler `s<n> space0`, the
///   console's four sampler words in hex (a comparison sampler with `compare`), `n` from 0
///   without gaps.
///
/// The rest of the interface is the console layout's (see [`without_translation`]).
#[derive(Debug, Clone, Default)]
struct Interface {
    group_base: Option<u32>,
    strides: bool,
    samplers: Vec<([u32; 4], bool)>,
}

/// G20 retains the translator's two-pass classifier as the control. This selects only the
/// extended classifier. All tracers, denoisers and atlas layout switches stay independent.
const LOCAL_CLASSIFIER: &str = "2620618869072a85";

fn extended_classifier() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| larp_core::switch::on_by_default("LARP_SHADOW_CLASSIFIER_EXT"))
}

fn use_translation(hash: &str, stage: &str, extended: impl FnOnce() -> bool) -> bool {
    stage == "compute" && hash.eq_ignore_ascii_case(LOCAL_CLASSIFIER) && !extended()
}

#[test]
fn shadow_classifier_control_only_bypasses_the_classifier() {
    assert!(use_translation(LOCAL_CLASSIFIER, "compute", || false));
    assert!(!use_translation(LOCAL_CLASSIFIER, "compute", || true));
    assert!(!use_translation(LOCAL_CLASSIFIER, "pixel", || unreachable!()));
    assert!(!use_translation("96ccb14ef981fd85", "compute", || unreachable!()));
}

fn entry(hash: &str, stage: &str) -> Option<&'static File> {
    if use_translation(hash, stage, extended_classifier) {
        return None;
    }
    let stage = STAGES.iter().find(|s| s.0 == stage)?.0;
    let hash = ReplacementHash::parse(hash)?;
    files().get(&(hash, stage))
}

fn pick_heap_variant(file: &File) -> Option<&File> {
    if larp_shader::emit::view_heap_limit() == (1 << 21) - 1 {
        return file.wide.as_deref();
    }
    Some(file)
}

/// The usable file for program `hash` of `stage`.
fn file(hash: &str, stage: &str) -> Option<&'static File> {
    entry(hash, stage).and_then(pick_heap_variant)
}

/// Reads the folder, once. Called at the start of `larp run` and
/// `translate`, before any program is translated; each stops on the error,
/// which names the folders looked for.
pub fn open() -> Result<(), String> {
    open_inner(false)
}

/// Play reads the folder before reserving low address space and making D3D12.
/// Defer the atlas choice until the actual device is known, without making
/// a probe device or moving device creation earlier in startup.
pub fn open_for_play() -> Result<(), String> {
    open_inner(true)
}

fn open_inner(play: bool) -> Result<(), String> {
    FOLDER
        .get_or_init(|| {
            if switched_off() {
                tracing::info!(
                    "shader replacements: off (LARP_SHADER_REPLACE=0), every shader is the translation's"
                );
                // The seven are the translation's, in the console's encoding: so are the writers.
                larp_shader::emit::set_shadow_atlas_form(ShadowAtlasForm::Console);
                return Ok(HashMap::new());
            }
            let dir = folder();
            let files = dir.and_then(|dir| {
                // Before the files load: an edit while reading changes this, so it fails closed.
                let _ = READ_IDENTITY.set(folder_identity(&dir));
                read(&dir)
            });
            match &files {
                Ok(files) => {
                    let choices = AtlasChoices::from_files(files);
                    if play {
                        // Normal run: host creation calls finish_play_atlas. Also
                        // handle the case where the host was already made.
                        let mut pending = PLAY_ATLAS.lock().unwrap_or_else(|e| e.into_inner());
                        if let Some(native) = crate::host::queried_native_16bit() {
                            choices.publish(native == Some(true));
                        } else {
                            *pending = Some(choices);
                        }
                    } else {
                        // Offline translate has no device. Prewarm has one and
                        // must use exactly the same policy as play on query failure.
                        choices.publish(crate::host::queried_native_16bit().is_none_or(|v| v == Some(true)));
                    }
                }
                Err(_) => larp_shader::emit::set_shadow_atlas_form(ShadowAtlasForm::Console),
            }
            files.map(compact)
        })
        .as_ref()
        .map(|_| ())
        .map_err(Clone::clone)
}

// Exact PSV0 contract of the seven compute programs. Both translated
// denoisers bind user data, the table and shifts. The five .interface
// tracers additionally bind the fixed structure view and two samplers.
fn atlas_bindings(tracer: bool) -> Vec<Binding> {
    let at = |kind, space, lower, structure| Binding { kind, space, lower, upper: lower, structure };
    let mut list = vec![
        at(2, USER_DATA_SPACE, 0, false),
        at(4, ROOT_CBV_SPACE, u32::from(SLOT_TABLES), false),
        at(4, ROOT_CBV_SPACE, u32::from(SLOT_SHIFTS), false),
    ];
    if tracer {
        list.extend([
            at(4, ROOT_CBV_SPACE, u32::from(SLOT_RTAS), true),
            at(1, SAMPLER_SPACE, 0, false),
            at(1, SAMPLER_SPACE, 1, false),
        ]);
    }
    list
}

const ATLAS_VIEW: View = View { k: 0, slot: 1, dword: 24, positions: false };
const ATLAS_SAMPLERS: [([u32; 4], bool); 2] = [
    ([0, 0x00c00000, 0x18500000, 0], false),
    ([0x92, 0x00c00000, 0x14000000, 0], false),
];

fn atlas_interface(file: &File, tracer: bool, native: bool) -> bool {
    if file.native_16bit && !native {
        return false;
    }
    let bindings = atlas_bindings(tracer);
    if file.bindings.len() != bindings.len() || !bindings.iter().all(|b| file.bindings.contains(b)) {
        return false;
    }
    if tracer {
        file.heap && file.views == [ATLAS_VIEW] && file.interface.as_ref().is_some_and(|i| {
            i.group_base == Some(7) && i.strides && i.samplers == ATLAS_SAMPLERS
        })
    } else {
        file.interface.is_none() && file.views.is_empty() && !file.heap
    }
}

fn atlas_tracer(hash: &str) -> bool {
    !matches!(hash, "b1eb5db361c10621" | "c07823591d4c66c0")
}

/// Check both heaps, as the descriptor capacity may not have been negotiated yet.
/// No alternate leaf or diagnostic variant may bypass the common encoding.
fn form_ready(files: &HashMap<(String, &'static str), File>, form: ShadowAtlasForm, native: bool) -> bool {
    form == ShadowAtlasForm::Console
        || SHADOW_ATLAS_REPLACEMENTS.iter().all(|hash| {
            files.get(&((*hash).to_owned(), "compute")).is_some_and(|base| {
                let tracer = atlas_tracer(hash);
                let variant = base.in_form(form);
                !std::ptr::eq(variant, base)
                    && base.leaf.is_none()
                    && base.counted.is_none()
                    && atlas_interface(variant, tracer, native)
                    && variant.wide.as_deref().is_some_and(|w| atlas_interface(w, tracer, native))
            })
        })
}

/// The form of the atlas the run uses, of the form the switches ask for and what the folder
/// has of it: that form if `ready` says so, else the next one down (the lamp fix needs the
/// layout; the layout needs nothing but itself), at last the console's, which always is.
fn effective_form(requested: ShadowAtlasForm, ready: impl Fn(ShadowAtlasForm) -> bool) -> ShadowAtlasForm {
    let order = [ShadowAtlasForm::Lamp, ShadowAtlasForm::Layout, ShadowAtlasForm::Console];
    let from = order.iter().position(|f| *f == requested).unwrap_or(order.len() - 1);
    order[from..].iter().copied().find(|f| ready(*f)).unwrap_or(ShadowAtlasForm::Console)
}

struct AtlasChoices {
    requested: ShadowAtlasForm,
    native: ShadowAtlasForm,
    portable: ShadowAtlasForm,
}

impl AtlasChoices {
    fn from_files(files: &HashMap<(String, &'static str), File>) -> Self {
        let requested = larp_shader::emit::requested_shadow_atlas_form();
        let choose = |native| effective_form(requested, |f| form_ready(files, f, native));
        Self { requested, native: choose(true), portable: choose(false) }
    }

    fn publish(self, native_16bit: bool) {
        let requested = self.requested;
        let form = if native_16bit { self.native } else { self.portable };
        larp_shader::emit::set_shadow_atlas_form(form);
        if form == requested {
            tracing::info!(?form, native_16bit, "shadow atlas: the seven replacements and the two translated writers take this form");
        } else {
            tracing::warn!(?requested, ?form, native_16bit,
                "shadow atlas: no complete compatible set for requested form, using one common encoding");
        }
    }
}

static PLAY_ATLAS: std::sync::Mutex<Option<AtlasChoices>> = std::sync::Mutex::new(None);

pub(crate) fn finish_play_atlas(native: Option<bool>) {
    if let Some(choices) = PLAY_ATLAS.lock().unwrap_or_else(|e| e.into_inner()).take() {
        choices.publish(native == Some(true));
    }
}

/// `LARP_SHADER_REPLACE=0` (or `off`): no replacement is read and every
/// shader is the translation's, to tell a fault that goes with a
/// replacement from one that does not without moving the folder.
fn switched_off() -> bool {
    std::env::var("LARP_SHADER_REPLACE").is_ok_and(|v| off_value(&v))
}

/// Whether a `LARP_SHADER_REPLACE` value is an off value: `0`, `off` or
/// `none`, in any case, the spaces and quotes around it left out. (`OFF`
/// was taken for a folder of that name, and `larp run` stopped at the start.)
fn off_value(value: &str) -> bool {
    let value = value.trim().trim_matches('"').trim();
    ["0", "off", "none"].iter().any(|off| value.eq_ignore_ascii_case(off))
}

/// The folder a `LARP_SHADER_REPLACE` value names, the spaces and quotes
/// around it left out as for the other folder variables
/// ([`larp_core::config::env_path_value`]): a cmd line's `set X=<folder> &&
/// ...` keeps the space before `&&`, `set X="<folder>"` keeps the quotes, and
/// the folder with either could not be read, which stopped `larp run` at the
/// start. Nothing left names none (the default folders are looked for, as
/// when it is unset).
fn named_folder(value: &std::ffi::OsStr) -> Option<PathBuf> {
    larp_core::config::env_path_value(value)
}

/// The usable files, read by [`open`] at the start.
fn files() -> &'static HashMap<(ReplacementHash, &'static str), File> {
    FOLDER.get().and_then(|f| f.as_ref().ok()).expect("shader_replace::open succeeded at the start")
}

/// Active replacements that cannot be used with the wide descriptor heap.
pub(super) fn missing_wide_variants() -> usize {
    FOLDER
        .get()
        .and_then(|folder| folder.as_ref().ok())
        .map_or(0, |files| {
            let leaf = sun_leaf_alpha();
            files
                .values()
                .filter(|file| file.wide.is_none() || (leaf && file.leaf.as_ref().is_some_and(|l| l.wide.is_none())))
                .count()
        })
}

/// What `LARP_SUN_LEAF_ALPHA` is when it is not set: the twenty sun shadow trace replacements
/// (`RTShadowTrace32*`) test the alpha of cut-out surfaces, as `shaders/replace/sun_leaf_alpha.hlsli` says.
/// Proposed off until a world run has shown the picture and the cost on the RTX 4080 (G09 of the
/// graphics fidelity plan); the console's own decisions are what the plain files make.
const SUN_LEAF_ALPHA_DEFAULT: bool = false;

/// `LARP_SUN_LEAF_ALPHA`'s value: `0`, `off`, `false` or `no` turn it off, `1`, `on`, `true` or `yes` on;
/// unset or blank gives `default`, and any other value is read as on, with the warning of every switch
/// (`larp_core::switch`).
fn sun_leaf_alpha_for(value: Option<&str>, default: bool) -> bool {
    match value.map(|v| v.trim().to_ascii_lowercase()).as_deref() {
        None | Some("") => default,
        Some("0" | "off" | "false" | "no") => false,
        Some("1" | "on" | "true" | "yes") => true,
        Some(other) => {
            tracing::warn!("LARP_SUN_LEAF_ALPHA: {other:?} is not a switch word, read as on; use 1 or 0");
            true
        }
    }
}

/// Whether the sun shadow traces' alpha test is on (`LARP_SUN_LEAF_ALPHA`, read once). Where the folder
/// has no `sun-leaf/` file for a program, its plain file is used whatever this says.
fn sun_leaf_alpha() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| {
        sun_leaf_alpha_for(std::env::var("LARP_SUN_LEAF_ALPHA").ok().as_deref(), SUN_LEAF_ALPHA_DEFAULT)
    })
}

/// The replacements' folder: `LARP_SHADER_REPLACE` when set (and not
/// [`switched_off`]), else the
/// first that exists of [`candidates`].
fn folder() -> Result<PathBuf, String> {
    if let Some(dir) = std::env::var_os("LARP_SHADER_REPLACE").as_deref().and_then(named_folder) {
        return Ok(dir);
    }
    let exe = std::env::current_exe()
        .map_err(|e| format!("no replacement shaders: the executable's folder is not known ({e})"))?;
    let at = exe.parent().unwrap_or(Path::new("."));
    let looked = candidates(at);
    let taken = first_folder(&looked).ok_or_else(|| {
        let looked: Vec<String> = looked.iter().map(|d| d.display().to_string()).collect();
        format!(
            "no replacement shaders: none of these folders exists: {} (LARP_SHADER_REPLACE=<folder> names another)",
            looked.join(", ")
        )
    })?;
    // #2918: a set that lost, or that the search path never reached, was invisible.
    tracing::info!(folder = %taken.display(), "shader replacements: the folder taken");
    let cwd = std::env::current_dir().ok();
    let others = other_sets(&taken, &looked, cwd.as_deref());
    if !others.is_empty() {
        let others: Vec<String> = others.iter().map(|d| d.display().to_string()).collect();
        tracing::info!(
            folders = %others.join(", "),
            "shader replacements: these other sets exist and are not the one taken"
        );
    }
    Ok(taken)
}

/// Where the replacements' folder is looked for, in order, from the
/// executable's folder `at`: beside the executable (a distribution's
/// layout), then the build tree's `target\shader-replace`, which `build.rs`
/// writes: one level up from `target\<profile>\` (a plain `cargo build`,
/// as the README builds) and two levels up from `target\<target>\<profile>\`
/// (a build with `--target`). `build.rs` writes only `target\shader-replace`,
/// so the folder one level up is tried only when it is `target`: under
/// `--target` it is `target\<target>`, and a stale `shader-replace` left
/// there must not win over the real one.
fn candidates(at: &Path) -> Vec<PathBuf> {
    let up = at.parent().filter(|d| d.file_name().is_some_and(|n| n.eq_ignore_ascii_case("target")));
    [Some(at), up, at.parent().and_then(Path::parent)]
        .into_iter()
        .flatten()
        .map(|d| d.join("shader-replace"))
        .collect()
}

/// The first of `looked` that is a folder.
fn first_folder(looked: &[PathBuf]) -> Option<PathBuf> {
    looked.iter().find(|d| d.is_dir()).cloned()
}

/// The sets that exist and are not `taken`: the candidates after it, and the
/// checkout's own build output when the working directory `cwd` is a
/// repository root -- a set a package's layout never searches, which is the
/// one #2918's report was shadowed by. Named in the log only: the folder
/// taken stays [`first_folder`]'s, so a distribution's install is never
/// overridden by whichever checkout the shell happens to be in.
fn other_sets(taken: &Path, looked: &[PathBuf], cwd: Option<&Path>) -> Vec<PathBuf> {
    let mut others: Vec<PathBuf> =
        looked.iter().filter(|dir| dir.as_path() != taken && dir.is_dir()).cloned().collect();
    let built = cwd
        .and_then(checkout_build_output)
        .filter(|built| built != taken && !others.contains(built));
    if let Some(built) = built {
        others.push(built);
    }
    others
}

/// A checkout's own `target\shader-replace`, when `cwd` is the repository root
/// (`Cargo.toml` beside it). `build.rs` writes that folder.
fn checkout_build_output(cwd: &Path) -> Option<PathBuf> {
    let built = cwd.join("target").join("shader-replace");
    (cwd.join("Cargo.toml").is_file() && built.is_dir()).then_some(built)
}

fn read(dir: &Path) -> Result<HashMap<(String, &'static str), File>, String> {
    let mut files = HashMap::new();
    let mut refused = 0u64;
    let entries = std::fs::read_dir(dir)
        .map_err(|e| format!("the replacement shaders' folder {} cannot be read: {e}", dir.display()))?;
    let mut paths: Vec<PathBuf> = entries.flatten().map(|e| e.path()).filter(|p| p.is_file()).collect();
    paths.sort();
    // The names as this pass saw them, for the warning below (no second listing).
    let names = file_names(&paths);
    let (declarations, paths): (Vec<PathBuf>, Vec<PathBuf>) =
        paths.into_iter().partition(|p| p.extension().is_some_and(|e| e == "views"));
    let (interfaces, paths): (Vec<PathBuf>, Vec<PathBuf>) =
        paths.into_iter().partition(|p| p.extension().is_some_and(|e| e == "interface"));
    for path in paths {
        match load(&path) {
            Ok((key, file)) => {
                files.insert(key, file);
            }
            Err(why) => {
                refused += 1;
                tracing::warn!(file = %path.display(), "shader replacement refused: {why}; the translation is used");
            }
        }
    }
    for path in declarations {
        let name = path.file_name().and_then(|n| n.to_str()).unwrap_or_default();
        let declared = key(name, ".views").ok_or_else(|| {
            "not named <16 lower-case hex digits>.<vertex|pixel|compute|mesh>.views".to_owned()
        });
        let declared = declared.and_then(|(hash, stage, _)| {
            let key = (hash, stage);
            if !files.contains_key(&key) {
                return Err(format!(
                    "a declaration of structure views with no usable {}.{}.dxil beside it",
                    key.0, key.1
                ));
            }
            let views = views(&path);
            match views {
                Ok((views, heap)) => {
                    let file = files.get_mut(&key).expect("checked above");
                    file.views = views;
                    file.heap = heap;
                    Ok(())
                }
                Err(why) => {
                    // The container was written to trace these views: without them it is not used.
                    let name = files.remove(&key).map(|f| f.path.display().to_string()).unwrap_or_default();
                    Err(format!("{why}; the replacement {name} beside it is not used"))
                }
            }
        });
        if let Err(why) = declared {
            refused += 1;
            tracing::warn!(file = %path.display(), "shader replacement refused: {why}; the translation is used");
        }
    }
    for path in interfaces {
        let name = path.file_name().and_then(|n| n.to_str()).unwrap_or_default();
        let declared = key(name, ".interface")
            .ok_or_else(|| "not named <16 lower-case hex digits>.<vertex|pixel|compute|mesh>.interface".to_owned())
            .and_then(|(hash, stage, _)| {
                let key = (hash, stage);
                if !files.contains_key(&key) {
                    return Err(format!("an interface with no usable {}.{}.dxil beside it", key.0, key.1));
                }
                let interface = read_interface(&path)?;
                files.get_mut(&key).expect("checked above").interface = Some(interface);
                Ok(())
            });
        if let Err(why) = declared {
            refused += 1;
            tracing::warn!(file = %path.display(), "shader replacement interface refused: {why}");
        }
    }
    attach_variants(dir, &mut files, &mut refused);
    REFUSED.fetch_add(refused, Relaxed);
    tracing::info!(
        folder = %dir.display(),
        usable = files.len(),
        with_structure_views = files.values().filter(|f| !f.views.is_empty()).count(),
        with_interface = files.values().filter(|f| f.interface.is_some()).count(),
        // Diagnostics builds only: plain builds never read `rt-counts/`.
        with_counters = files.values().filter(|f| f.counted.is_some()).count(),
        with_sun_leaf_alpha = files.values().filter(|f| f.leaf.is_some()).count(),
        sun_leaf_alpha = sun_leaf_alpha(),
        refused,
        "shader replacements: folder read"
    );
    if let Some(why) = nothing_usable(files.len(), &names) {
        tracing::warn!(folder = %dir.display(), "shader replacements: {why}");
    }
    Ok(files)
}

fn load_variant(path: &Path, base: &File, label: &str, refused: &mut u64) -> Option<File> {
    if !path.is_file() {
        return None;
    }
    match load(path) {
        Ok((_, mut variant)) => {
            variant.views.clone_from(&base.views);
            variant.interface.clone_from(&base.interface);
            variant.heap = base.heap;
            Some(variant)
        }
        Err(why) => {
            *refused += 1;
            tracing::warn!(file = %path.display(), "{label} shader replacement refused: {why}");
            None
        }
    }
}

fn compact(
    files: HashMap<(String, &'static str), File>,
) -> HashMap<(ReplacementHash, &'static str), File> {
    files
        .into_iter()
        .map(|((hash, stage), file)| {
            let hash =
                ReplacementHash::parse(&hash).expect("key() validated the replacement hash");
            ((hash, stage), file)
        })
        .collect()
}

/// A variant inherits the portable file's interface and structure views.
/// Only installed replacements qualify, so removing one also removes its variant.
fn attach_variants(dir: &Path, files: &mut HashMap<(String, &'static str), File>, refused: &mut u64) {
    for file in files.values_mut() {
        let fname = file
            .path
            .file_name()
            .expect("loaded from the folder")
            .to_owned();
        file.wide = load_variant(&dir.join("heap-2097152").join(&fname), file, "wide", refused).map(Box::new);
        if let Some(mut od) = load_variant(&dir.join("nvidia-od").join(&fname), file, "-Od", refused) {
            od.wide = load_variant(
                &dir.join("nvidia-od").join("heap-2097152").join(&fname),
                file,
                "-Od wide",
                refused,
            )
            .map(Box::new);
            file.od = Some(Box::new(od));
        }
        // The two other forms of the shadow atlas (`atlas/`, `lamp/`, each with its wide
        // build): the seven programs have them, [`AtlasChoices`] says which the run uses.
        for (folder, label) in [("atlas", "atlas"), ("lamp", "lamp")] {
            let Some(mut form) = load_variant(&dir.join(folder).join(&fname), file, label, refused) else {
                continue;
            };
            form.wide = load_variant(
                &dir.join(folder).join("heap-2097152").join(&fname),
                file,
                &format!("{label} wide"),
                refused,
            )
            .map(Box::new);
            if folder == "atlas" {
                file.atlas = Some(Box::new(form));
            } else {
                file.lamp = Some(Box::new(form));
            }
        }
        // The counters only a diagnostics build reads (`crate::rt`, positions):
        // a plain build leaves the folder alone.
        if cfg!(feature = "diagnostics")
            && let Some(mut counted) =
                load_variant(&dir.join("rt-counts").join(&fname), file, "counters", refused)
        {
            counted.wide =
                load_variant(&dir.join("rt-counts").join("heap-2097152").join(&fname), file, "counters wide", refused)
                    .map(Box::new);
            file.counted = Some(Box::new(counted));
        }
        // The sun shadows' alpha test: the same program compiled with `-DLARP_SUN_LEAF_ALPHA=1`.
        if let Some(mut leaf) = load_variant(&dir.join("sun-leaf").join(&fname), file, "sun leaf alpha", refused) {
            leaf.wide = load_variant(
                &dir.join("sun-leaf").join("heap-2097152").join(&fname),
                file,
                "sun leaf alpha wide",
                refused,
            )
            .map(Box::new);
            file.leaf = Some(Box::new(leaf));
        }
    }
}

/// The file names of `paths` (those that are not valid Unicode left out).
fn file_names(paths: &[PathBuf]) -> Vec<String> {
    paths.iter().filter_map(|p| p.file_name()?.to_str().map(str::to_owned)).collect()
}

/// Whether `name` is an HLSL source, by its extension in any case.
fn is_hlsl(name: &str) -> bool {
    Path::new(name).extension().is_some_and(|e| e.eq_ignore_ascii_case("hlsl"))
}

/// Why a folder that gave no usable replacement deserves a warning: every
/// program then runs as translated, and the ray tracing programs among them
/// (the distant shadow traces, the shadow rays, the VBuffer trace) walk the
/// console's own structures, which nothing builds under host ray tracing, so
/// their effects silently miss (`rt::walks_unbuilt`). The usual cause is
/// naming the HLSL sources (`shaders\replace`) in place of the compiled
/// folder the build writes (`target\shader-replace`). `None` when something
/// is usable.
fn nothing_usable(usable: usize, names: &[String]) -> Option<String> {
    if usable > 0 {
        return None;
    }
    let sources = names.iter().filter(|n| is_hlsl(n)).count();
    Some(if sources > 0 {
        format!(
            "no usable replacement: the folder holds {sources} HLSL sources (.hlsl), not compiled .dxil files; \
             name the compiled folder the build writes (target\\shader-replace, or bin\\shader-replace in the \
             package). Without them ray traced shadows and reflections are missing"
        )
    } else {
        "no usable replacement in the folder: every program runs as translated, and ray traced shadows and \
         reflections are missing (LARP_SHADER_REPLACE=0 is the way to run without them on purpose)"
            .to_owned()
    })
}

#[cfg(test)]
#[test]
fn a_folder_of_sources_or_of_nothing_is_warned_about_and_a_usable_one_is_not() {
    let names = |list: &[&str]| list.iter().map(|n| (*n).to_owned()).collect::<Vec<_>>();
    let sources = names(&["002e93a6cc2aa355.compute.hlsl", "002e93a6cc2aa355.compute.views"]);
    assert!(nothing_usable(0, &sources).is_some_and(|w| w.contains("1 HLSL sources") && w.contains("target\\shader-replace")));
    assert!(nothing_usable(0, &names(&[])).is_some_and(|w| w.contains("no usable replacement in the folder")));
    assert_eq!(nothing_usable(85, &sources), None);
    // Any case of the extension.
    assert!(nothing_usable(0, &names(&["002E93A6CC2AA355.COMPUTE.HLSL"])).is_some_and(|w| w.contains("1 HLSL sources")));
}

#[cfg(test)]
#[test]
fn a_folder_of_hlsl_sources_reads_as_nothing_usable_and_its_names_give_the_hint() {
    let dir = std::env::temp_dir().join(format!("larp-shader-replace-sources-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    for name in ["002e93a6cc2aa355.compute.hlsl", "02737aba304c298a.compute.HLSL", "002e93a6cc2aa355.compute.views"] {
        std::fs::write(dir.join(name), b"// source, not a container").unwrap();
    }
    let files = read(&dir).expect("a readable folder");
    let mut paths: Vec<PathBuf> = std::fs::read_dir(&dir).unwrap().flatten().map(|e| e.path()).collect();
    paths.sort();
    let warning = nothing_usable(files.len(), &file_names(&paths));
    std::fs::remove_dir_all(&dir).unwrap();
    assert!(files.is_empty());
    assert!(warning.is_some_and(|w| w.contains("2 HLSL sources") && w.contains("target\\shader-replace")));
}

/// The (hash, stage name, stage) a file of the folder is for, by its name:
/// `<16 lower-case hex digits>.<stage><suffix>`.
fn key(name: &str, suffix: &str) -> Option<(String, &'static str, ShaderKind)> {
    name.strip_suffix(suffix)
        .and_then(|stem| stem.split_once('.'))
        .filter(|(hash, _)| ReplacementHash::parse(hash).is_some())
        .and_then(|(hash, stage)| STAGES.iter().find(|s| s.0 == stage).map(|s| (hash.to_owned(), s.0, s.1)))
}

/// The structure views a `.views` file declares: one per line, `<k> <root
/// parameter> <dword>` (decimal; `#` begins a comment), `k` below
/// `RTAS_VIEWS` and each at most once, the dword a multiple of 8 (a view
/// descriptor is 32 bytes), optionally followed by the word `positions`
/// ([`View`]); and a line `heap` for a replacement that also picks
/// structures from the view heap. Whether it has that line.
fn views(path: &Path) -> Result<(Vec<View>, bool), String> {
    let text = std::fs::read_to_string(path).map_err(|e| format!("unreadable: {e}"))?;
    let mut views: Vec<View> = Vec::new();
    let mut heap = false;
    for (n, line) in text.lines().enumerate() {
        let line = line.split('#').next().unwrap_or_default().trim();
        if line.is_empty() {
            continue;
        }
        if line == "heap" {
            heap = true;
            continue;
        }
        let bad =
            |what: &str| format!("line {}: {what} (a line is `<k> <root parameter> <dword>` [positions])", n + 1);
        let mut words: Vec<&str> = line.split_whitespace().collect();
        let positions = words.len() == 4 && words[3] == "positions";
        if positions {
            words.pop();
        }
        let words: Vec<u32> = words
            .into_iter()
            .map(str::parse)
            .collect::<Result<_, _>>()
            .map_err(|_| bad("not three decimal numbers"))?;
        let &[k, slot, dword] = words.as_slice() else {
            return Err(bad("not three numbers"));
        };
        if k >= u32::from(RTAS_VIEWS) {
            return Err(bad(&format!("structure view {k}: there are {RTAS_VIEWS} (t{SLOT_RTAS}..)")));
        }
        let slot = u8::try_from(slot).map_err(|_| bad(&format!("root parameter {slot}")))?;
        if dword % 8 != 0 {
            return Err(bad(&format!("dword {dword} is not the start of a descriptor (a multiple of 8)")));
        }
        if views.iter().any(|v| u32::from(v.k) == k) {
            return Err(bad(&format!("structure view {k} declared twice")));
        }
        views.push(View { k: k as u8, slot, dword, positions });
    }
    if views.is_empty() {
        return Err("it declares no structure view".to_owned());
    }
    Ok((views, heap))
}

/// What an `.interface` file declares ([`Interface`]).
fn read_interface(path: &Path) -> Result<Interface, String> {
    let text = std::fs::read_to_string(path).map_err(|e| format!("unreadable: {e}"))?;
    let mut f = Interface::default();
    for (n, line) in text.lines().enumerate() {
        let line = line.split('#').next().unwrap_or_default().trim();
        if line.is_empty() {
            continue;
        }
        let bad = |what: &str| format!("line {}: {what}", n + 1);
        let words: Vec<&str> = line.split_whitespace().collect();
        match words.as_slice() {
            ["user", index, "group-base"] => {
                let index = index.parse().map_err(|_| bad("not a decimal user-data dword"))?;
                if f.group_base.replace(index).is_some() {
                    return Err(bad("the group base declared twice"));
                }
            }
            ["strides"] => f.strides = true,
            ["sampler", at, w @ ..] if (4..=5).contains(&w.len()) => {
                let at: usize = at.parse().map_err(|_| bad("not a decimal sampler number"))?;
                if at != f.samplers.len() {
                    return Err(bad(&format!("sampler {at} where s{} comes next", f.samplers.len())));
                }
                let compare = match w.get(4) {
                    None => false,
                    Some(&"compare") => true,
                    Some(_) => return Err(bad("the word after the sampler's four is not `compare`")),
                };
                let mut words = [0u32; 4];
                for (k, word) in w[..4].iter().enumerate() {
                    words[k] = u32::from_str_radix(word.trim_start_matches("0x"), 16)
                        .map_err(|_| bad("a sampler word that is not hex"))?;
                }
                f.samplers.push((words, compare));
            }
            _ => {
                return Err(bad(
                    "not `user <index> group-base`, `strides` or `sampler <n> <four hex words> [compare]`",
                ));
            }
        }
    }
    Ok(f)
}

/// A file of the folder: its key (hash, stage) and contents, or why it is
/// refused.
fn load(path: &Path) -> Result<((String, &'static str), File), String> {
    let name = path.file_name().and_then(|n| n.to_str()).unwrap_or_default();
    let Some((hash, stage, kind)) = key(name, ".dxil") else {
        return Err(
            "not named <16 lower-case hex digits>.<vertex|pixel|compute|mesh>.dxil (or .views, a declaration)".to_owned()
        );
    };
    let mut bytes = std::fs::read(path).map_err(|e| format!("unreadable: {e}"))?;
    let c = Container::parse(&bytes).map_err(|e| format!("its container does not parse ({e})"))?;
    if c.size != bytes.len() {
        return Err(format!("{} bytes, its container {}", bytes.len(), c.size));
    }
    let part = c.part(FourCC::DXIL).ok_or("a container without a DXIL part")?;
    let program = DxilProgram::parse(part.data).map_err(|e| format!("its DXIL part does not parse: {e}"))?;
    if program.kind != kind {
        return Err(format!("a {:?} program, named {stage}", program.kind));
    }
    if c.part(FourCC::RTS0).is_some() {
        return Err("it has a root signature of its own (RTS0); the host's is made from the translation".to_owned());
    }
    let bindings = bindings(&c)?;
    let native_16bit = uses_native_16bit(&c);
    let digest = larp_shader::emit::container_digest(&bytes);
    let digest_set = bytes[4..20] != digest;
    if digest_set {
        bytes[4..20].copy_from_slice(&digest);
    }
    let file = File {
        path: path.to_owned(),
        bytes,
        digest_set,
        bindings,
        native_16bit,
        views: Vec::new(),
        heap: false,
        interface: None,
        wide: None,
        od: None,
        counted: None,
        leaf: None,
        atlas: None,
        lamp: None,
    };
    Ok(((hash, stage), file))
}

/// `SFI0`'s feature bit for native 16-bit (low precision) types, which dxc
/// sets for a program compiled with `-enable-16bit-types` that uses them
/// (`float16_t`, `uint16_t`).
const SFI0_NATIVE_LOW_PRECISION: u64 = 1 << 18;

/// Whether the container's program uses native 16-bit types (its `SFI0`
/// feature bits), which only a device with native 16-bit shader operations
/// runs.
fn uses_native_16bit(c: &Container) -> bool {
    c.part(FourCC::SFI0)
        .and_then(|p| p.data.get(..8))
        .is_some_and(|b| u64::from_le_bytes(b.try_into().expect("8 bytes")) & SFI0_NATIVE_LOW_PRECISION != 0)
}

/// Why a replacement cannot run on the host device, if it cannot: its
/// program uses native 16-bit types (`uses`) and the device reports no
/// native 16-bit shader operations (`device`, `crate::host::native_16bit_ops`).
/// An unknown answer (no host device yet, as offline, or a failed query)
/// refuses nothing: the pipeline's creation is then the test.
fn device_refusal(uses: bool, device: Option<bool>) -> Option<&'static str> {
    (uses && device == Some(false)).then_some(
        "it uses native 16-bit types (float16_t) and the host device has no native 16-bit shader operations",
    )
}

/// The resources a container binds by register (`PSV0`: the runtime
/// info's size and the info, the resource count, the record size, the
/// records, each starting type, space, lower and upper register, from
/// version 1 (24-byte records) then the resource kind and flags).
fn bindings(c: &Container) -> Result<Vec<Binding>, String> {
    let psv = c.part(FourCC::PSV0).ok_or("no PSV0 part: its bindings cannot be checked")?.data;
    let word = |at: usize| {
        psv.get(at..at + 4)
            .map(|b| u32::from_le_bytes(b.try_into().expect("4 bytes")))
            .ok_or_else(|| "a PSV0 part cut short".to_owned())
    };
    let info = word(0)? as usize;
    let count = word(4 + info)? as usize;
    if count == 0 {
        return Ok(Vec::new());
    }
    let stride = word(8 + info)? as usize;
    if stride < 16 {
        return Err(format!("PSV0 resource records of {stride} bytes"));
    }
    (0..count)
        .map(|i| {
            let at = 12 + info + i * stride;
            Ok(Binding {
                kind: word(at)?,
                space: word(at + 4)?,
                lower: word(at + 8)?,
                upper: word(at + 12)?,
                structure: stride >= 24 && word(at + 16)? == KIND_STRUCTURE,
            })
        })
        .collect()
}

/// Whether the host's root signature declares register `register` of
/// binding `b`'s kind for a stage translated as `host`
/// (`pipeline::host::HostPipeline::new`): user data as root constants at
/// `b0 space0`, root views at `b/t/u<root parameter> space1` (SRVs and UAVs
/// are raw views or, the layer's own, root descriptors), immediate samplers
/// at `s<n> space0`. A structure binds only at a host structure's slot
/// (`t<SLOT_RTAS + k>`), and nothing else does.
fn declared(host: &HostShader, b: &Binding, register: u32) -> bool {
    let root = |slots: &[u8]| b.space == ROOT_CBV_SPACE && u8::try_from(register).is_ok_and(|r| slots.contains(&r));
    match b.kind {
        2 => {
            (b.space == USER_DATA_SPACE && register == 0 && host.user_data_dwords() > 0) || root(&host.root_cbvs)
        }
        4 => root(&host.root_srvs) && u8::try_from(register).is_ok_and(is_rtas_slot) == b.structure,
        7 => root(&host.root_uavs),
        1 => b.space == SAMPLER_SPACE && (register as usize) < host.static_samplers.len(),
        _ => false,
    }
}

/// What the host declares for a stage translated as `host`, for the log.
fn interface(host: &HostShader) -> String {
    let slots = |s: &[u8]| s.iter().map(u8::to_string).collect::<Vec<_>>().join(",");
    let user = host
        .user_data
        .iter()
        .map(|u| format!("{}:{}/{:?}/{}", u.index, u.slot, u.root, u.dword))
        .collect::<Vec<_>>()
        .join(" ");
    let (structures, raw): (Vec<u8>, Vec<u8>) = host.root_srvs.iter().partition(|&&s| is_rtas_slot(s));
    format!(
        "user data b0 space0 {} dwords [dword:root parameter/type/dword {user}]; root CBVs b space1 [{}]; raw SRVs t \
         space1 [{}]; structures t space1 [{}]; raw UAVs u space1 [{}]; immediate samplers s0..s{} space0",
        host.user_data_dwords(),
        slots(&host.root_cbvs),
        slots(&raw),
        slots(&structures),
        slots(&host.root_uavs),
        host.static_samplers.len() as i64 - 1,
    )
}

/// The declared structure views, for the log: `t<slot>=<root parameter>/<dword>`, and
/// `+positions` for one declared with them.
fn views_text(views: &[View]) -> String {
    if views.is_empty() {
        return "none declared".to_owned();
    }
    let positions = |v: &View| {
        if v.positions {
            format!("+positions(u{},u{})", crate::rt::SLOT_INSTANCES + v.k, crate::rt::SLOT_POOL)
        } else {
            String::new()
        }
    };
    views
        .iter()
        .map(|v| format!("t{}={}/{}{}", SLOT_RTAS + v.k, v.slot, v.dword, positions(v)))
        .collect::<Vec<_>>()
        .join(" ")
}

/// Whether a container binds the positions' pool (`u<SLOT_POOL> space1`).
fn reads_positions(file: &File) -> bool {
    file.bindings.iter().any(|b| {
        b.kind == 7 && b.space == ROOT_CBV_SPACE && (b.lower..=b.upper).contains(&u32::from(crate::rt::SLOT_POOL))
    })
}

/// vkd3d-proton's hash of a shader (`vkd3d_shader_hash`, FNV-1 over the
/// bytes): the name of its dumps (`VKD3D_SHADER_DUMP_PATH`).
fn fnv1(bytes: &[u8]) -> u64 {
    bytes.iter().fold(0xcbf2_9ce4_8422_2325u64, |h, &b| h.wrapping_mul(0x0000_0100_0000_01b3) ^ u64::from(b))
}

/// `host` with the structure views `views` declared as the translation of a
/// substituted walk declares them (`emit::sites`): root SRV `SLOT_RTAS + k`,
/// and a user-data dword of kind `USER_RTAS + k` naming the view's table and
/// dword, at the first dword after the translation's last (so the root
/// constants, `user_data_dwords`, cover it). A view the translation already
/// declares must be declared at the same place; why not otherwise.
fn with_views(host: &HostShader, views: &[View]) -> Result<HostShader, String> {
    let mut with = host.clone();
    for v in views {
        let root = RootType::Other(USER_RTAS + u32::from(v.k));
        if let Some(u) = host.user_data.iter().find(|u| u.root == root) {
            if (u.slot, u.dword) != (v.slot, v.dword) {
                return Err(format!(
                    "it declares structure view {} at root parameter {} dword {}, the translation at root parameter {} \
                     dword {}",
                    v.k, v.slot, v.dword, u.slot, u.dword
                ));
            }
        } else {
            let index = with.user_data.iter().map(|u| u.index + 1).max().unwrap_or(0);
            with.user_data.push(UserData { index, slot: v.slot, root, dword: v.dword });
        }
        let slot = SLOT_RTAS + v.k;
        if !with.root_srvs.contains(&slot) {
            with.root_srvs.push(slot);
        }
        if v.positions {
            for slot in [crate::rt::SLOT_INSTANCES + v.k, crate::rt::SLOT_POOL, SLOT_RT_COUNTS] {
                if !with.root_uavs.contains(&slot) {
                    with.root_uavs.push(slot);
                }
            }
        }
    }
    Ok(with)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum NvidiaShadowPolicy {
    UseO3,
    UseOd,
    SkipByOverride,
    SkipMissingOd,
}

/// Selects how `191ecaed66eea3b1` (`CS_ShadowRenderTiledCascades`) is loaded:
/// - Only NVIDIA Blackwell (`RTX 50xx`) on `616.00..621.00` triggers `ptxas` OOM
///   (#249/#230/#520/#750); it automatically selects the `-Od` sidecar (falling back to
///   `SkipMissingOd` if `nvidia-od/` is absent).
/// - Ada/Ampere/Turing (`#1201`) keep the `-O3` replacement so blocky shadows do not regress.
/// - `LARP_NVIDIA_SHADOW_REPLACE` overrides: `1`/`o3`/`on`, `od`, or `0`/`off`/`skip`.
fn nvidia_shadow_policy(
    hash: &str,
    stage: &str,
    env_override: Option<&str>,
    driver_version: Option<u32>,
    is_blackwell: bool,
    has_od: bool,
) -> NvidiaShadowPolicy {
    if stage != "compute" || hash != "191ecaed66eea3b1" {
        return NvidiaShadowPolicy::UseO3;
    }
    match env_override.map(|v| v.trim().to_ascii_lowercase()).as_deref() {
        Some("1" | "o3" | "on") => return NvidiaShadowPolicy::UseO3,
        Some("od") => {
            return if has_od {
                NvidiaShadowPolicy::UseOd
            } else {
                NvidiaShadowPolicy::UseO3
            };
        }
        Some("0" | "off" | "skip") => return NvidiaShadowPolicy::SkipByOverride,
        _ => {}
    }
    if is_blackwell && driver_version.is_some_and(|v| (61600..62100).contains(&v)) {
        return if has_od {
            NvidiaShadowPolicy::UseOd
        } else {
            NvidiaShadowPolicy::SkipMissingOd
        };
    }
    NvidiaShadowPolicy::UseO3
}

/// Reads NVIDIA driver/Blackwell metadata only if the host D3D12 device is
/// already initialized. Offline `larp translate` runs without a host device and
/// must not lazily initialize D3D12 here, because host creation mutates the
/// process-wide `HOST_MAX_WAVE` mid-run (#3238).
fn initialized_nvidia_shadow_info<T>(
    cell: &std::sync::OnceLock<Option<T>>,
    inspect: impl FnOnce(&T) -> (Option<u32>, bool),
) -> (Option<u32>, bool) {
    match crate::host::initialized(cell) {
        Some(host) => inspect(host),
        None => (None, false),
    }
}

/// Puts the replacement for program `hash` of `stage`, if the folder has a
/// usable one, in place of `host`'s code, with the structure views it
/// declares added to the interface. The file's path when it did.
pub fn apply(hash: &str, stage: &str, host: &mut HostShader) -> Option<&'static Path> {
    let base = entry(hash, stage)?;
    // The form of the shadow atlas the run settled on (`settle_form`): for the seven programs of
    // it their build in that form, for any other program the file itself.
    let atlas = larp_shader::emit::shadow_atlas_form();
    let form = base.in_form(atlas);
    // The sun shadows' alpha test's file (`LARP_SUN_LEAF_ALPHA`) when it is on and the program has one for
    // the heap in use; else a diagnostics build's counters variant, when it has one; else the plain file
    // (in the atlas form, for the seven programs that have one).
    let leaf_variant = base.leaf.as_deref().filter(|_| sun_leaf_alpha()).and_then(pick_heap_variant);
    if let Some(leaf) = leaf_variant {
        tracing::info!(hash, file = %leaf.path.display(), "shader replacement: the sun shadows' alpha test's (LARP_SUN_LEAF_ALPHA)");
    }
    let o3_variant = leaf_variant
        .or_else(|| base.counted.as_deref().and_then(pick_heap_variant))
        .or_else(|| pick_heap_variant(form));
    let od_variant = base.od.as_deref().and_then(pick_heap_variant);
    let env = std::env::var("LARP_NVIDIA_SHADOW_REPLACE").ok();
    let file = if stage == "compute" && hash == "191ecaed66eea3b1" {
        let (ver, blackwell) = initialized_nvidia_shadow_info(crate::host::host_cell(), |h| {
            (h.nvidia_driver_version(), h.is_nvidia_blackwell())
        });
        match nvidia_shadow_policy(hash, stage, env.as_deref(), ver, blackwell, od_variant.is_some()) {
            NvidiaShadowPolicy::SkipByOverride => {
                tracing::warn!(hash, "shader replacement skipped by LARP_NVIDIA_SHADOW_REPLACE override");
                return None;
            }
            NvidiaShadowPolicy::SkipMissingOd => {
                if let Some(version) = ver {
                    tracing::warn!(
                        hash,
                        driver = format_args!("{}.{:02}", version / 100, version % 100),
                        "shader replacement skipped on NVIDIA Blackwell 616-620 driver (nvidia-od sidecar missing; set LARP_NVIDIA_SHADOW_REPLACE=1 to force)"
                    );
                } else {
                    tracing::warn!(hash, "shader replacement skipped (nvidia-od sidecar missing)");
                }
                return None;
            }
            NvidiaShadowPolicy::UseOd => {
                let driver = ver.map_or_else(|| "override".to_owned(), |v| format!("{}.{:02}", v / 100, v % 100));
                tracing::info!(
                    hash,
                    driver = %driver,
                    "shader replacement using -Od variant for 191ecaed66eea3b1 on NVIDIA Blackwell 616-620 driver to avoid compiler OOM (#249) while keeping shadow fixes (#1201/#1215)"
                );
                od_variant?
            }
            NvidiaShadowPolicy::UseO3 => {
                if env
                    .as_deref()
                    .is_some_and(|v| v.trim().eq_ignore_ascii_case("od"))
                    && od_variant.is_none()
                {
                    tracing::warn!(
                        hash,
                        stage,
                        "LARP_NVIDIA_SHADOW_REPLACE=od requested, but nvidia-od variant is missing; falling back to default replacement"
                    );
                }
                o3_variant?
            }
        }
    } else {
        o3_variant?
    };
    if let Some(why) = device_refusal(file.native_16bit, crate::host::native_16bit_ops()) {
        REFUSED.fetch_add(1, Relaxed);
        tracing::warn!(
            hash,
            stage,
            file = %file.path.display(),
            "shader replacement refused: {why}; the translation is used"
        );
        mixed_atlas(hash, atlas);
        return None;
    }
    let mut with = match with_views(host, &file.views) {
        Ok(with) => with,
        Err(why) => {
            REFUSED.fetch_add(1, Relaxed);
            tracing::warn!(
                hash,
                stage,
                file = %file.path.display(),
                "shader replacement refused: {why}; the translation is used"
            );
            mixed_atlas(hash, atlas);
            return None;
        }
    };
    // Translated pure-table shaders decode raw-view shifts from `t252` bits
    // 28..29 and omit `SLOT_SHIFTS` (`t253`) from `root_srvs`. Replacement
    // HLSL shaders receive stripped `t252` words and still read `t253`, which
    // the host always keeps populated.
    if !with.root_srvs.contains(&SLOT_SHIFTS)
        && file.bindings.iter().any(|b| {
            b.kind == 4
                && !b.structure
                && b.space == ROOT_CBV_SPACE
                && b.lower <= u32::from(SLOT_SHIFTS)
                && u32::from(SLOT_SHIFTS) <= b.upper
        })
    {
        with.root_srvs.push(SLOT_SHIFTS);
    }
    let undeclared = file.bindings.iter().find_map(|b| {
        let unbounded = b.upper < b.lower || b.upper - b.lower >= 256;
        (unbounded || (b.lower..=b.upper).any(|r| !declared(&with, b, r))).then_some(b)
    });
    if let Some(b) = undeclared {
        REFUSED.fetch_add(1, Relaxed);
        tracing::warn!(
            hash,
            stage,
            file = %file.path.display(),
            "shader replacement refused: it binds {b}, which the host does not declare for this program (it \
             declares: {}); the translation is used",
            interface(&with)
        );
        mixed_atlas(hash, atlas);
        return None;
    }
    *host = with;
    host.dxil = file.bytes.clone();
    // The replacement's own code says how it reads its views: no place is
    // shown an unsigned twin for it (`crate::halves`).
    host.half_views.clear();
    host.half_accesses = 0;
    // And it takes every entry of its tables as a view's slot alone: none
    // is named by its bytes' place for it
    // (`larp_shader::emit::BYTES_IN_HEAP`).
    host.slot_views = host
        .user_data
        .iter()
        .filter(|u| u.root == RootType::Table)
        .map(|u| (u.slot, larp_shader::emit::EVERY_ENTRY))
        .collect::<std::collections::BTreeSet<_>>()
        .into_iter()
        .collect();
    // (nor are the translation's meetings its)
    host.lds_meetings = [0; 2];
    REPLACED.fetch_add(1, Relaxed);
    if file.heap {
        let mut heap = HEAP.lock().unwrap_or_else(|e| e.into_inner());
        let hash = ReplacementHash::parse(hash).expect("entry validated the replacement hash");
        if !heap.contains(&hash) {
            heap.push(hash);
        }
    }
    tracing::info!(
        hash,
        stage,
        file = %file.path.display(),
        size = file.bytes.len(),
        blake3 = %&blake3::hash(&file.bytes).to_hex()[..16],
        vkd3d_hash = format_args!("{:016x}", fnv1(&file.bytes)),
        digest = if file.digest_set { "set (the file's did not match)" } else { "kept" },
        structure_views = %views_text(&file.views),
        heap_structures = file.heap,
        positions = if reads_positions(file) { "read" } else { "not read" },
        interface = %interface(host),
        "shader replaced"
    );
    Some(&file.path)
}

/// A program of the shadow atlas whose replacement was refused runs as translated, in the
/// console's encoding, while the others of the nine take `atlas`: the atlas is then a mix that the
/// tiled lighting reads wrong. Said (the nine cannot change form once the writers are translated);
/// `LARP_SHADOW_ATLAS_LAYOUT=0` runs all of them in the console's.
fn mixed_atlas(hash: &str, atlas: ShadowAtlasForm) {
    if atlas != ShadowAtlasForm::Console && SHADOW_ATLAS_REPLACEMENTS.contains(&hash) {
        tracing::error!(
            hash,
            ?atlas,
            "shadow atlas: this program runs as translated (console encoding) while the others of the atlas take \
             the form given: the local shadows read wrong; LARP_SHADOW_ATLAS_LAYOUT=0 runs all in the console's"
        );
    }
}

/// Program `hash` of `stage` does not translate: said if the folder has a
/// replacement for it, which then is not used.
pub fn untranslated(hash: &str, stage: &str) {
    let Some(file) = file(hash, stage) else {
        return;
    };
    if file.interface.is_some() {
        // Its interface from the layout was refused: said there.
        return;
    }
    UNTRANSLATED.fetch_add(1, Relaxed);
    tracing::warn!(
        hash,
        stage,
        file = %file.path.display(),
        "shader replacement not used: the program does not translate, and its binding interface comes from the \
         translation"
    );
}

/// For program `hash` of `stage`, which does not translate, the interface
/// its replacement's `.interface` file asks for, if the folder has both: what
/// [`apply`] then puts the replacement in. Made from the console layout
/// `native`, as the translation binds the same parameters:
/// - user data for each `Constants` and `Table` parameter: dword `d` of the
///   parameter at index `user_data + d` (a parameter's ranges share it);
/// - the table lists `t<SLOT_TABLES>` when a table holds views;
/// - root descriptors (`Descriptor` parameters) as root views `b`, `t` or
///   `u<root parameter> space1` by the kind the used-resource list gives (a
///   root UAV gets no bias dword: the replacement reads it from its start);
/// - what the file adds ([`Interface`]).
///
/// A program with a spilled user-data table is refused (its parameters'
/// dwords are not where the layout says), as is a layout parameter of another
/// kind.
pub fn without_translation(hash: &str, stage: &str, native: &NativeProgram) -> Option<HostShader> {
    let file = file(hash, stage)?;
    let f = file.interface.as_ref()?;
    let refuse = |why: String| {
        REFUSED.fetch_add(1, Relaxed);
        tracing::warn!(hash, stage, file = %file.path.display(), "shader replacement refused: {why}");
        None
    };
    if larp_shader::spill::is_spilled(native) {
        return refuse("the program does not translate and has a spilled user-data table".to_owned());
    }
    let mut host = HostShader {
        stage: native.stage,
        dxil: Vec::new(),
        user_data: Vec::new(),
        samplers: Vec::new(),
        static_samplers: Vec::new(),
        root_cbvs: Vec::new(),
        root_srvs: Vec::new(),
        root_uavs: Vec::new(),
        root_indexed_views: Vec::new(),
        half_views: Vec::new(),
        half_accesses: 0,
        lds_meetings: [0; 2],
        constant_reads: Vec::new(),
        slot_views: Vec::new(),
        direct_views: Vec::new(),
    };
    for p in &native.layout {
        match p.root {
            RootType::Constants | RootType::Table => {
                for dword in 0..p.sgprs.max(1) {
                    let index = u32::from(p.user_data) + dword;
                    if !host.user_data.iter().any(|u| u.index == index) {
                        host.user_data.push(UserData { index, slot: p.slot, root: p.root, dword });
                    }
                }
            }
            RootType::Descriptor => {
                let kinds: Vec<ResourceType> =
                    native.used.iter().filter(|u| u.slot == p.slot && u.root == p.root).map(|u| u.kind).collect();
                let list = match kinds.first() {
                    Some(ResourceType::Cbv) => &mut host.root_cbvs,
                    Some(ResourceType::Srv) => &mut host.root_srvs,
                    Some(ResourceType::Uav) => &mut host.root_uavs,
                    _ => return refuse(format!("root descriptor parameter {} is read as {kinds:?}", p.slot)),
                };
                if !list.contains(&p.slot) {
                    list.push(p.slot);
                }
            }
            RootType::ImmediateSampler | RootType::ResourceHeap | RootType::SamplerHeap => {}
            RootType::Other(n) => return refuse(format!("a layout parameter of kind {n}")),
        }
    }
    let views_in_tables =
        native.used.iter().any(|u| u.root == RootType::Table && !matches!(u.kind, ResourceType::Sampler));
    if views_in_tables {
        host.root_srvs.push(SLOT_TABLES);
    }
    if f.strides {
        host.root_srvs.push(SLOT_STRIDES);
    }
    // The bytes each raw buffer view of the heap begins early by, as the
    // translation binds them for a program that reads views from tables or
    // the heap.
    if views_in_tables || f.strides {
        host.root_srvs.push(SLOT_SHIFTS);
    }
    if let Some(index) = f.group_base {
        if host.user_data.iter().any(|u| u.index == index) {
            return refuse(format!("user-data dword {index} is the layout's and the group base's"));
        }
        host.user_data.push(UserData { index, slot: 0, root: RootType::Other(USER_GROUP_BASE), dword: 0 });
    }
    for &(words, compare) in &f.samplers {
        let s = StaticSampler::from_words_for(words, compare);
        host.samplers.push(words);
        host.static_samplers.push(s);
    }
    host.user_data.sort_by_key(|u| u.index);
    WITHOUT.fetch_add(1, Relaxed);
    tracing::debug!(
        hash,
        stage,
        file = %file.path.display(),
        interface = %interface(&host),
        "shader replacement: the program does not translate, the replacement's interface is made from the console \
         layout and its .interface file"
    );
    Some(host)
}

/// Whether the replacement in use for program `hash` picks structures from
/// the view heap (its `.views` file's `heap` line).
pub fn heap_structures(hash: &str) -> bool {
    ReplacementHash::parse(hash).is_some_and(|hash| {
        HEAP.lock()
            .unwrap_or_else(|e| e.into_inner())
            .contains(&hash)
    })
}

/// Programs replaced, files refused and files for programs that do not
/// translate (and have no interface of their own), since the start.
pub fn counts() -> [u64; 3] {
    [REPLACED.load(Relaxed), REFUSED.load(Relaxed), UNTRANSLATED.load(Relaxed)]
}

/// The diagnostics report's line.
#[cfg(feature = "diagnostics")]
pub(crate) fn report() {
    let [replaced, refused, untranslated] = counts();
    let without_translation = WITHOUT.load(Relaxed);
    tracing::debug!(
        replaced,
        without_translation,
        refused,
        untranslated,
        "shader replacements since the start: programs replaced, of which without a translation (an interface \
         from the layout), files refused (when the folder was read or at the program's first use), files for \
         programs that do not translate"
    );
}

#[cfg(test)]
mod tests {
    use super::{NvidiaShadowPolicy, nvidia_shadow_policy};

    #[test]
    fn fullres_shadow_broadcast_uses_the_active_lds_address() {
        let source = include_str!("../../../shaders/replace/4e816e1ef600ddcf.compute.hlsl");
        // The guest sets v7 to zero at 0x1ee0 before ds_read_b32 at 0x1ef0.
        // HLSL also executes the read in lanes that discard its result.
        let (_, load) = source.split_once("uint _6363 = ").unwrap();
        assert_eq!(load.split_once(';').unwrap().0.trim(), "_65[0u]");
        // EXEC is narrowed to the tile origin at 0x1ed0. Only this
        // lane may consume the broadcast and publish the next result.
        assert!(source.contains("bool _190 = _204 == 0u;"));
        let (_, after_read) = load.split_once("GroupMemoryBarrierWithGroupSync();").unwrap();
        let (writer, _) = after_read.split_once("GroupMemoryBarrierWithGroupSync();").unwrap();
        let writer = writer
            .lines()
            .filter(|line| !line.trim_start().starts_with("//"))
            .flat_map(str::split_whitespace)
            .collect::<Vec<_>>()
            .join(" ");
        assert!(writer.starts_with("if (_190) { bool reuse = _6363 > 255u;"));
        assert!(writer.contains("_65[0u] = result;"));
        assert_eq!(source.matches("_6363").count(), 2);
    }

    #[test]
    fn checkerboard_shadow_raw_loads_apply_their_own_slot_shift() {
        let source = include_str!("../../../shaders/replace/559d9f0184e15fe3.compute.hlsl");
        // An outer shifted load cannot supply the shift of a nested lookup.
        let mut loads = 0;
        for tail in source.split("heap_srv_raw(").skip(1) {
            let (slot, call) = tail.split_once(')').unwrap();
            let Some(args) = call.strip_prefix(".Load<uint>(") else { continue };
            assert!(args.starts_with(&format!("shifted({slot}, ")), "unshifted raw slot {slot}");
            loads += 1;
        }
        assert_eq!(loads, 65);
    }

    /// A raw view starts up to 12 bytes before the console's (`t253`), so every
    /// access through one adds its own slot's shift: the calls on
    /// `heap_srv_raw` and `heap_uav_raw`, and those on a variable made from
    /// them. The files that name their views `heap_ByteAddressBuffer` add it
    /// in statements of their own and are not read here.
    #[test]
    fn every_heap_raw_access_applies_its_own_slot_shift() {
        /// `text` from after an opening parenthesis, cut at its closing one.
        fn argument(text: &str) -> Option<(&str, &str)> {
            let mut depth = 1;
            for (i, c) in text.char_indices() {
                depth += i32::from(c == '(') - i32::from(c == ')');
                if depth == 0 {
                    return Some((&text[..i], &text[i + 1..]));
                }
            }
            None
        }
        let dir = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../shaders/replace");
        let (mut calls, mut unshifted) = (0, Vec::new());
        for entry in std::fs::read_dir(dir).unwrap() {
            let path = entry.unwrap().path();
            if !path.extension().is_some_and(|e| e == "hlsl" || e == "hlsli") {
                continue;
            }
            let name = path.file_name().unwrap().to_string_lossy().into_owned();
            let source = std::fs::read_to_string(&path).unwrap();
            let source: String = source.lines().flat_map(|l| [l.split("//").next().unwrap(), "\n"]).collect();
            let line = |rest: &str| source[..source.len() - rest.len()].matches('\n').count() + 1;
            for helper in ["heap_srv_raw", "heap_uav_raw"] {
                for (at, _) in source.match_indices(helper) {
                    let after = &source[at + helper.len()..];
                    let Some(after) = after.strip_prefix('(').or_else(|| after.strip_prefix("_nu(")) else { continue };
                    let (slot, rest) = argument(after).unwrap();
                    if slot.starts_with("uint ") {
                        continue; // the helper itself
                    }
                    let slot = slot.strip_prefix("NonUniformResourceIndex(").map_or(slot, |s| argument(s).unwrap().0);
                    if let Some(call) = rest.strip_prefix('.') {
                        calls += 1;
                        let args = call.split_once('(').unwrap().1;
                        if !args.starts_with(&format!("shifted({slot}, ")) {
                            unshifted.push(format!("{name}:{} {slot}", line(after)));
                        }
                        continue;
                    }
                    // `ByteAddressBuffer h = heap_srv_raw(s_x);`, its shift in `sh_x`.
                    let view = source[..at].trim_end().strip_suffix('=').expect("a call or a variable").trim_end();
                    let view = view.rsplit(char::is_whitespace).next().unwrap();
                    let shift = format!("shifted_by({}, ", slot.replacen("s_", "sh_", 1));
                    for (at, dotted) in source.match_indices(&format!("{view}.")) {
                        calls += 1;
                        let args = source[at + dotted.len()..].split_once('(').unwrap().1;
                        if !args.starts_with(&shift) {
                            unshifted.push(format!("{name}:{} {slot}", line(args)));
                        }
                    }
                }
            }
        }
        assert!(calls > 1000, "only {calls} raw accesses found");
        assert!(unshifted.is_empty(), "{} raw accesses without their slot's shift:\n{}", unshifted.len(), unshifted.join("\n"));
    }

    #[test]
    fn replacement_folder_is_looked_for_beside_the_exe_then_in_both_build_tree_layouts() {
        use std::path::Path;
        let repo = Path::new("repo");
        let target = repo.join("target");
        // `cargo build --release -p larp`: target\release\larp.exe, and build.rs
        // writes target\shader-replace, one level up.
        let plain = target.join("release");
        assert_eq!(
            super::candidates(&plain),
            vec![
                plain.join("shader-replace"),
                target.join("shader-replace"),
                repo.join("shader-replace"),
            ]
        );
        // `--target x86_64-pc-windows-msvc`: target\<target>\release\larp.exe,
        // two levels up, as before, and not target\<target>\shader-replace,
        // which the build never writes.
        let explicit = target.join("x86_64-pc-windows-msvc").join("release");
        assert_eq!(super::candidates(&explicit), vec![explicit.join("shader-replace"), target.join("shader-replace")]);
    }

    #[test]
    fn a_stale_target_triple_shader_replace_does_not_win_over_the_build_output() {
        let unique = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap().as_nanos();
        let repo = std::env::temp_dir().join(format!("larp-shader-replace-order-{}-{unique}", std::process::id()));
        let triple = repo.join("target").join("x86_64-pc-windows-msvc");
        let built = repo.join("target").join("shader-replace");
        std::fs::create_dir_all(triple.join("shader-replace")).unwrap();
        std::fs::create_dir_all(triple.join("release")).unwrap();
        std::fs::create_dir_all(&built).unwrap();
        let found = super::first_folder(&super::candidates(&triple.join("release")));
        std::fs::remove_dir_all(&repo).unwrap();
        assert_eq!(found, Some(built));
    }

    #[test]
    fn the_sets_that_lose_or_are_never_searched_are_named_and_the_taken_one_is_not() {
        let unique = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap().as_nanos();
        let root = std::env::temp_dir().join(format!("larp-shader-replace-others-{}-{unique}", std::process::id()));
        let repo = root.join("repo");
        let package_bin = root.join("Larp").join("bin");
        let packaged = package_bin.join("shader-replace");
        let sibling = root.join("Larp").join("shader-replace");
        let built = repo.join("target").join("shader-replace");
        std::fs::create_dir_all(&packaged).unwrap();
        std::fs::create_dir_all(&sibling).unwrap();
        std::fs::create_dir_all(&built).unwrap();
        std::fs::write(repo.join("Cargo.toml"), "[workspace]\n").unwrap();
        let looked = vec![packaged.clone(), sibling.clone()];
        // Started from the checkout: its build output is named although the
        // search path never reached it, and the candidates after `taken` too.
        let from_checkout = super::other_sets(&packaged, &looked, Some(&repo));
        // Started from a package: nothing of the checkout is named.
        let from_package = super::other_sets(&packaged, &looked, Some(&package_bin));
        // A build output that is already a candidate is not named twice.
        let candidate_copy = super::other_sets(&packaged, &looked, Some(&repo));
        let deduplicated = super::other_sets(&built, &[packaged.clone(), built.clone()], Some(&repo));
        // Every set is the taken one: nothing to say.
        let alone = super::other_sets(&packaged, std::slice::from_ref(&packaged), None);
        std::fs::remove_dir_all(&root).unwrap();
        assert_eq!(from_checkout, vec![sibling.clone(), built.clone()]);
        assert_eq!(from_package, vec![sibling.clone()]);
        assert_eq!(candidate_copy, from_checkout);
        assert_eq!(deduplicated, vec![packaged]);
        assert!(alone.is_empty());
    }

    #[test]
    fn no_set_that_exists_is_reported_as_none() {
        let unique = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap().as_nanos();
        let root = std::env::temp_dir().join(format!("larp-shader-replace-none-{}-{unique}", std::process::id()));
        std::fs::create_dir_all(&root).unwrap();
        let looked = vec![root.join("bin").join("shader-replace"), root.join("target").join("shader-replace")];
        let taken = super::first_folder(&looked);
        let others = super::other_sets(&root, &looked, Some(&root));
        std::fs::remove_dir_all(&root).unwrap();
        assert_eq!(taken, None);
        assert!(others.is_empty());
    }

    #[test]
    fn replacement_hash_uses_inline_u64_and_preserves_filename_format() {
        assert_eq!(
            std::mem::size_of::<super::ReplacementHash>(),
            std::mem::size_of::<u64>()
        );
        let hash = super::ReplacementHash::parse("191ecaed66eea3b1").unwrap();
        assert_eq!(hash.0, 0x191ecaed66eea3b1);

        assert!(super::ReplacementHash::parse("191ECAED66EEA3B1").is_none());
        assert!(super::ReplacementHash::parse("191ecaed66eea3").is_none());
        assert!(super::ReplacementHash::parse("191ecaed66eea3bZ").is_none());
        let (parsed, stage, _) = super::key("191ecaed66eea3b1.compute.dxil", ".dxil").unwrap();
        assert_eq!(super::ReplacementHash::parse(&parsed), Some(hash));
        assert_eq!(stage, "compute");
        assert!(super::key("191ECAED66EEA3B1.compute.dxil", ".dxil").is_none());
    }

    #[test]
    fn nvidia_shadow_policy_scopes_oom_workaround_to_blackwell_and_selects_od() {
        const H: &str = "191ecaed66eea3b1";
        assert_eq!(nvidia_shadow_policy(H, "compute", None, Some(61742), false, true), NvidiaShadowPolicy::UseO3);
        assert_eq!(nvidia_shadow_policy(H, "compute", None, Some(61692), false, false), NvidiaShadowPolicy::UseO3);

        for drv in [61656, 61664, 61692, 61714] {
            assert_eq!(nvidia_shadow_policy(H, "compute", None, Some(drv), true, true), NvidiaShadowPolicy::UseOd);
            assert_eq!(
                nvidia_shadow_policy(H, "compute", None, Some(drv), true, false),
                NvidiaShadowPolicy::SkipMissingOd
            );
        }

        assert_eq!(nvidia_shadow_policy(H, "compute", None, Some(62147), true, true), NvidiaShadowPolicy::UseO3);
        assert_eq!(nvidia_shadow_policy(H, "compute", None, None, true, true), NvidiaShadowPolicy::UseO3);

        assert_eq!(nvidia_shadow_policy(H, "compute", Some("1"), Some(61664), true, true), NvidiaShadowPolicy::UseO3);
        assert_eq!(nvidia_shadow_policy(H, "compute", Some("o3"), Some(61664), true, true), NvidiaShadowPolicy::UseO3);
        assert_eq!(nvidia_shadow_policy(H, "compute", Some("od"), Some(61742), false, true), NvidiaShadowPolicy::UseOd);
        assert_eq!(nvidia_shadow_policy(H, "compute", Some("od"), Some(61742), false, false), NvidiaShadowPolicy::UseO3);
        assert_eq!(nvidia_shadow_policy(H, "compute", Some("0"), Some(61742), false, true), NvidiaShadowPolicy::SkipByOverride);
        assert_eq!(nvidia_shadow_policy(H, "compute", Some("off"), Some(62147), true, true), NvidiaShadowPolicy::SkipByOverride);
        assert_eq!(nvidia_shadow_policy(H, "compute", Some("0"), Some(62147), true, true), NvidiaShadowPolicy::SkipByOverride);
        assert_eq!(nvidia_shadow_policy("07c93bfb77fecebb", "compute", Some("0"), Some(61664), true, true), NvidiaShadowPolicy::UseO3);
    }

    #[test]
    fn nvidia_shadow_info_skips_uninitialized_host_without_creating_device() {
        use std::sync::OnceLock;
        const H: &str = "191ecaed66eea3b1";

        let uninitialized: OnceLock<Option<(Option<u32>, bool)>> = OnceLock::new();
        let mut called = false;
        let (ver, blackwell) = super::initialized_nvidia_shadow_info(&uninitialized, |&(v, b)| {
            called = true;
            (v, b)
        });
        assert!(!called);
        assert!(uninitialized.get().is_none());
        assert_eq!((ver, blackwell), (None, false));
        assert_eq!(
            nvidia_shadow_policy(H, "compute", None, ver, blackwell, true),
            NvidiaShadowPolicy::UseO3
        );
        assert_eq!(
            nvidia_shadow_policy(H, "compute", Some("od"), ver, blackwell, true),
            NvidiaShadowPolicy::UseOd
        );

        let initialized: OnceLock<Option<(Option<u32>, bool)>> = OnceLock::new();
        let _ = initialized.set(Some((Some(61714), true)));
        let (ver, blackwell) = super::initialized_nvidia_shadow_info(&initialized, |&(v, b)| (v, b));
        assert_eq!((ver, blackwell), (Some(61714), true));
        assert_eq!(
            nvidia_shadow_policy(H, "compute", None, ver, blackwell, true),
            NvidiaShadowPolicy::UseOd
        );
    }
}

#[cfg(test)]
mod native_16bit_tests {
    use super::{Container, device_refusal, uses_native_16bit};

    /// A container of one `SFI0` part holding `flags`.
    fn with_features(flags: u64) -> Vec<u8> {
        let mut bytes = Vec::new();
        bytes.extend_from_slice(b"DXBC");
        bytes.extend_from_slice(&[0; 16]);
        bytes.extend_from_slice(&1u16.to_le_bytes());
        bytes.extend_from_slice(&0u16.to_le_bytes());
        bytes.extend_from_slice(&52u32.to_le_bytes());
        bytes.extend_from_slice(&1u32.to_le_bytes());
        bytes.extend_from_slice(&36u32.to_le_bytes());
        bytes.extend_from_slice(b"SFI0");
        bytes.extend_from_slice(&8u32.to_le_bytes());
        bytes.extend_from_slice(&flags.to_le_bytes());
        bytes
    }

    #[test]
    fn the_native_low_precision_feature_bit_is_read_from_sfi0() {
        // What dxc 1.10 writes for a cs_6_6 program using float16_t with
        // -enable-16bit-types (0x40000), alone and with other feature bits beside it.
        for flags in [0x4_0000, 0x4_0000 | 0x4000 | 0x2] {
            let bytes = with_features(flags);
            assert!(uses_native_16bit(&Container::parse(&bytes).unwrap()), "{flags:#x}");
        }
        for flags in [0, 0x4000 | 0x2, 0x10] {
            let bytes = with_features(flags);
            assert!(!uses_native_16bit(&Container::parse(&bytes).unwrap()), "{flags:#x}");
        }
        // No SFI0 part: nothing is required.
        let mut none = with_features(0);
        none.truncate(32);
        none[24..28].copy_from_slice(&32u32.to_le_bytes());
        none[28..32].copy_from_slice(&0u32.to_le_bytes());
        assert!(!uses_native_16bit(&Container::parse(&none).unwrap()));
    }

    #[test]
    fn only_a_device_known_to_lack_native_16bit_ops_refuses_a_16bit_replacement() {
        assert!(device_refusal(true, Some(false)).is_some_and(|why| why.contains("16-bit")));
        assert_eq!(device_refusal(true, Some(true)), None);
        // Unknown (no host device yet, offline translate, failed query): not refused here.
        assert_eq!(device_refusal(true, None), None);
        for device in [Some(false), Some(true), None] {
            assert_eq!(device_refusal(false, device), None);
        }
    }
}

#[cfg(test)]
mod env_tests {
    use super::{named_folder, off_value};
    use std::ffi::OsStr;
    use std::path::PathBuf;

    #[test]
    fn the_off_values_are_read_whatever_their_case_and_spaces() {
        for v in ["0", "off", "none", "OFF", "Off", " None ", "0 ", "\"off\""] {
            assert!(off_value(v), "{v:?} turns the replacements off");
        }
        for v in ["1", r"D:\shaders", "offline"] {
            assert!(!off_value(v), "{v:?} is not an off value");
        }
    }

    #[test]
    fn a_named_folder_is_taken_without_the_spaces_around_it() {
        // `set LARP_SHADER_REPLACE=D:\x && larp ...` in cmd keeps the space
        // before `&&`; Windows names never end in a space.
        assert_eq!(named_folder(OsStr::new(r"D:\larp\shader-replace ")), Some(PathBuf::from(r"D:\larp\shader-replace")));
        assert_eq!(named_folder(OsStr::new(r"D:\larp\shader-replace")), Some(PathBuf::from(r"D:\larp\shader-replace")));
        // cmd keeps the quotes of `set X="D:\My Games\shader-replace"`.
        assert_eq!(
            named_folder(OsStr::new(r#""D:\My Games\shader-replace" "#)),
            Some(PathBuf::from(r"D:\My Games\shader-replace"))
        );
        // Only spaces or quotes: as if unset, the default folders are looked for.
        assert_eq!(named_folder(OsStr::new("  ")), None);
        assert_eq!(named_folder(OsStr::new(r#""""#)), None);
    }
}

/// `LARP_SUN_LEAF_ALPHA`: the switch, the twenty sources' wiring and the compiled variants' contract.
#[cfg(test)]
mod sun_leaf_tests {
    use super::{File, SUN_LEAF_ALPHA_DEFAULT, load, sun_leaf_alpha_for};
    use larp_shader::emit::validator::Validator;
    use std::path::{Path, PathBuf};

    /// The twenty `RTShadowTrace32*` sun shadow trace replacements.
    const SUN_TRACES: [&str; 20] = [
        "1250dc0656b3c091",
        "221925bf9ed4e06e",
        "22f3f0f74693bff9",
        "43ce3255529b200a",
        "534b3645dd344ab2",
        "693d1d787d4a22eb",
        "7ec122fc9eedf367",
        "813783478ebb80e6",
        "881646f629ed5b13",
        "9701445db7a7e2f9",
        "9ad3577822ed8af2",
        "a41f0b553a07e79d",
        "a96bb7e19625fc8d",
        "b1e1f8b58b12a8bb",
        "c2d3fdeffa839418",
        "d50c03da6d935d87",
        "e9c39e7efe3c508d",
        "f656e96a62bb116b",
        "fb515ca95d694c18",
        "ffd9788ba9fec033",
    ];

    fn repo() -> PathBuf {
        Path::new(env!("CARGO_MANIFEST_DIR")).join("..").join("..")
    }

    #[test]
    fn the_switch_reads_its_words_and_keeps_the_default_when_unset_or_blank() {
        for on in [true, false] {
            assert_eq!(sun_leaf_alpha_for(None, on), on);
            assert_eq!(sun_leaf_alpha_for(Some(""), on), on);
            assert_eq!(sun_leaf_alpha_for(Some("  "), on), on);
        }
        for word in ["0", "off", "OFF", "false", "No", " 0 "] {
            assert!(!sun_leaf_alpha_for(Some(word), true), "{word:?}");
        }
        for word in ["1", "on", "TRUE", "yes", " 1 ", "2"] {
            assert!(sun_leaf_alpha_for(Some(word), false), "{word:?}");
        }
        // The proposal the build ships until the world run has shown the picture and the cost.
        assert!(!sun_leaf_alpha_for(None, SUN_LEAF_ALPHA_DEFAULT));
    }

    /// Each of the twenty sources calls the alpha test at every site of its walks, and only there: one
    /// `SUN_CAND` before each body call, one `SUN_KIND3` in each body, the include after `view_shifts`.
    #[test]
    fn every_walk_site_of_the_twenty_sources_is_wired_once() {
        let mut sites = 0;
        for hash in SUN_TRACES {
            let path = repo().join("shaders").join("replace").join(format!("{hash}.compute.hlsl"));
            let source = std::fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
            let bodies = source.matches("\nbool site").count();
            assert!(bodies >= 2, "{hash}: {bodies} walk bodies");
            assert_eq!(source.matches("&& site").count(), bodies, "{hash}: calls of the bodies");
            assert_eq!(source.matches("&& SUN_CAND(rq) && site").count(), bodies, "{hash}: SUN_CAND");
            assert_eq!(source.matches(" = SUN_KIND3(").count(), bodies, "{hash}: SUN_KIND3");
            // The console's kind-3 test stays the macro's first argument: one per body, none moved.
            assert_eq!(source.matches("SUN_KIND3((true && (true && (true && (3u == (7u & ").count(), bodies, "{hash}");
            let include = "#include \"sun_leaf_alpha.hlsli\"";
            let (before, after) = source.split_once(include).unwrap_or_else(|| panic!("{hash}: no include"));
            assert_eq!(source.matches(include).count(), 1, "{hash}: include");
            assert!(before.contains("ByteAddressBuffer view_shifts : register(t253, space1);"), "{hash}: view_shifts first");
            assert!(!after.contains("ByteAddressBuffer view_shifts"), "{hash}: view_shifts declared once, before");
            sites += bodies;
        }
        assert_eq!(sites, 256, "the sites of the twenty sources");
    }

    /// The plain file has no define, so the header is two macros that leave the source as it was.
    #[test]
    fn the_header_without_its_define_is_two_inert_macros() {
        let header = std::fs::read_to_string(repo().join("shaders").join("replace").join("sun_leaf_alpha.hlsli"))
            .expect("shaders/replace/sun_leaf_alpha.hlsli");
        let (inert, active) = header.split_once("#else").expect("an #ifndef LARP_SUN_LEAF_ALPHA branch");
        assert!(inert.contains("#define SUN_CAND(rq) true"));
        assert!(inert.contains("#define SUN_KIND3(kind3, records, record, shift, smp) (kind3)"));
        assert!(!inert.contains("ResourceDescriptorHeap"));
        // The active branch keeps what the console decided where no test applies, and its reject bits.
        assert!(active.contains("(kinds & 245760u) != 0u || !(threshold > 0.0f)"));
        assert!(active.contains("return kind3;"));
        // The facing rule of the see-through kinds the console rejects.
        assert!(active.contains("(kinds & 512u) != 0u || (!sun_leaf_front && (kinds & 256u) == 0u)"));
        // Mip level 0 and the UV wrapped: the sun's rays have no distance level.
        assert!(active.contains("SampleLevel(smp, tuv, 0.0f).w"));
    }

    fn loaded(path: &Path) -> File {
        load(path).unwrap_or_else(|why| panic!("{}: {why}", path.display())).1
    }

    /// The compiled `sun-leaf/` files bind exactly what the plain ones do (the host's root signature is made
    /// from the translation, so a variant that bound anything else would be refused at its first use), for the
    /// 1,000,000 and the 2,097,152 slot heap. Needs the build's output (`cargo build -p larp`, which `cargo
    /// test --workspace` has made); with no build output at all there is nothing to compare.
    #[test]
    fn the_compiled_variants_bind_what_the_plain_files_bind() {
        let out = repo().join("target").join("shader-replace");
        if !out.is_dir() {
            eprintln!("no {}: nothing compiled to compare", out.display());
            return;
        }
        // The DXIL validator of the Windows SDK (`dxil.dll`, as `larp translate --validate` uses): every
        // file of both heaps must pass it; without it on this machine the build's dxc did not sign either.
        let mut validator = Validator::default_path().and_then(|p| Validator::load(Some(&p)).ok());
        if validator.is_none() {
            eprintln!("no dxil.dll: the containers are not validated here");
        }
        for hash in SUN_TRACES {
            let name = format!("{hash}.compute.dxil");
            for sub in ["", "heap-2097152"] {
                let plain = loaded(&out.join(sub).join(&name));
                let leaf = loaded(&out.join("sun-leaf").join(sub).join(&name));
                assert_eq!(leaf.bindings, plain.bindings, "{hash} {sub}: the PSV0 bindings");
                assert_eq!(leaf.native_16bit, plain.native_16bit, "{hash} {sub}: native 16-bit use");
                assert_ne!(leaf.bytes, plain.bytes, "{hash} {sub}: the variant is the same program");
                assert!(!leaf.digest_set && !plain.digest_set, "{hash} {sub}: compiled without validation");
                if let Some(validator) = validator.as_mut() {
                    for (what, file) in [("plain", &plain), ("sun-leaf", &leaf)] {
                        validator
                            .validate(&mut file.bytes.clone())
                            .unwrap_or_else(|why| panic!("{hash} {sub} {what}: the DXIL validator: {why}"));
                    }
                }
            }
        }
    }
}

/// The three forms of the shadow atlas: which one a run takes of what the switches ask for and the
/// folder holds, so that the seven replacements and the two translated writers agree.
#[cfg(test)]
mod atlas_form_tests {
    use super::{File, ShadowAtlasForm, effective_form, SHADOW_ATLAS_REPLACEMENTS};

    use ShadowAtlasForm::{Console, Lamp, Layout};
    use std::collections::HashMap;
    use std::path::PathBuf;

    fn form_ready(files: &HashMap<(String, &'static str), File>, form: ShadowAtlasForm) -> bool {
        super::form_ready(files, form, true)
    }

    fn blank(name: &str) -> File {
        File {
            path: PathBuf::from(name),
            bytes: Vec::new(),
            digest_set: false,
            bindings: Vec::new(),
            native_16bit: false,
            views: Vec::new(),
            heap: false,
            interface: None,
            wide: None,
            od: None,
            counted: None,
            leaf: None,
            atlas: None,
            lamp: None,
        }
    }

    /// A program with a build in each form asked for, each with a wide one if `wide`.
    fn program(hash: &str, forms: &[ShadowAtlasForm], wide: bool) -> File {
        let make = |name: &str| {
            let mut f = blank(name);
            let tracer = super::atlas_tracer(hash);
            f.bindings = super::atlas_bindings(tracer);
            if tracer {
                f.heap = true;
                f.views.push(super::ATLAS_VIEW);
                f.interface = Some(super::Interface {
                    group_base: Some(7),
                    strides: true,
                    samplers: super::ATLAS_SAMPLERS.to_vec(),
                });
            }
            f
        };
        let mut base = make(hash);
        base.wide = Some(Box::new(make(hash)));
        for form in forms {
            let mut variant = make(&format!("{hash} {form:?}"));
            variant.wide = wide.then(|| Box::new(make(&format!("{hash} {form:?} wide"))));
            match form {
                Layout => base.atlas = Some(Box::new(variant)),
                Lamp => base.lamp = Some(Box::new(variant)),
                Console => unreachable!("the console's form is the folder's own"),
            }
        }
        base
    }

    fn folder(forms: &[ShadowAtlasForm], wide: bool) -> HashMap<(String, &'static str), File> {
        SHADOW_ATLAS_REPLACEMENTS.iter().map(|h| ((*h).to_owned(), "compute")).zip(
            SHADOW_ATLAS_REPLACEMENTS.iter().map(|h| program(h, forms, wide)),
        ).collect()
    }

    #[test]
    fn the_requested_form_is_taken_when_it_is_complete_else_the_next_one_down() {
        let all = |_| true;
        assert_eq!(effective_form(Lamp, all), Lamp);
        assert_eq!(effective_form(Layout, all), Layout);
        assert_eq!(effective_form(Console, all), Console);
        // no lamp build: the layout, the lamp fix needs it
        assert_eq!(effective_form(Lamp, |f| f != Lamp), Layout);
        // neither: the console's
        assert_eq!(effective_form(Lamp, |f| f == Console), Console);
        assert_eq!(effective_form(Layout, |f| f == Console), Console);
        // the layout is not given up for a lamp build that is there, if it was not asked for
        assert_eq!(effective_form(Layout, |f| f != Layout), Console);
        // nothing is ready, not even the console's: still the console's
        assert_eq!(effective_form(Lamp, |_| false), Console);
    }

    #[test]
    fn a_form_is_ready_when_all_seven_have_it_and_its_wide_build() {
        let both = folder(&[Layout, Lamp], true);
        assert!(form_ready(&both, Console));
        assert!(form_ready(&both, Layout));
        assert!(form_ready(&both, Lamp));
        assert_eq!(super::effective_form(Lamp, |f| form_ready(&both, f)), Lamp);

        // without the wide builds a run with the 2M-slot heap would use the translation for them
        let narrow = folder(&[Layout, Lamp], false);
        assert!(!form_ready(&narrow, Layout) && !form_ready(&narrow, Lamp));
        assert_eq!(super::effective_form(Lamp, |f| form_ready(&narrow, f)), Console);

        // only the layout built
        let layout_only = folder(&[Layout], true);
        assert_eq!(super::effective_form(Lamp, |f| form_ready(&layout_only, f)), Layout);

        // an old folder: the console's builds only
        let old = folder(&[], true);
        assert_eq!(super::effective_form(Lamp, |f| form_ready(&old, f)), Console);
        assert!(form_ready(&HashMap::new(), Console));
        assert!(!form_ready(&HashMap::new(), Layout));
    }

    #[test]
    fn both_heaps_and_all_seven_programs_must_run_on_the_actual_device() {
        for hash in SHADOW_ATLAS_REPLACEMENTS {
            for wide in [false, true] {
                let mut files = folder(&[Layout, Lamp], true);
                let key = (hash.to_owned(), "compute");
                let lamp = files.get_mut(&key).unwrap().lamp.as_mut().unwrap();
                let file = if wide { lamp.wide.as_mut().unwrap() } else { lamp };
                file.native_16bit = true;
                let choose = |native| effective_form(Lamp, |f| super::form_ready(&files, f, native));
                assert_eq!(choose(false), Layout);
                assert_eq!(choose(true), Lamp);
            }
        }
    }

    #[test]
    fn one_bad_atlas_interface_disqualifies_the_whole_form() {
        let out = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../target/shader-replace");
        if !out.is_dir() {
            return;
        }
        let mut files = super::read(&out).expect("built shader replacements");
        let choose = |files: &_| effective_form(Lamp, |f| form_ready(files, f));
        assert_eq!(choose(&files), Lamp);
        assert!(form_ready(&files, Layout));
        assert_eq!(effective_form(Lamp, |f| super::form_ready(&files, f, false)), Console);
        let key = ("07c93bfb77fecebb".to_owned(), "compute");
        let perturb_view = |files: &mut HashMap<(String, &'static str), File>| {
            files.get_mut(&key).unwrap().lamp.as_mut().unwrap().wide.as_mut().unwrap().views[0].dword ^= 1;
        };
        perturb_view(&mut files);
        assert_eq!(choose(&files), Layout);
        perturb_view(&mut files);
        files.get_mut(&key).unwrap().lamp.as_mut().unwrap().interface = None;
        assert_eq!(choose(&files), Layout);
        let dn = files.get_mut(&("c07823591d4c66c0".to_owned(), "compute")).unwrap();
        dn.atlas.as_mut().unwrap().bindings[0].upper = u32::MAX;
        assert_eq!(choose(&files), Console);
    }

    #[test]
    fn one_missing_program_gives_up_the_form_for_all() {
        let mut files = folder(&[Layout, Lamp], true);
        // the Full program lost its lamp build
        let full = files.get_mut(&("07c93bfb77fecebb".to_owned(), "compute")).unwrap();
        full.lamp = None;
        assert!(form_ready(&files, Layout) && !form_ready(&files, Lamp));
        // one of the seven absent from the folder altogether
        files.remove(&("96ccb14ef981fd85".to_owned(), "compute"));
        assert!(!form_ready(&files, Layout));
        assert_eq!(super::effective_form(Lamp, |f| form_ready(&files, f)), Console);
    }

    #[test]
    fn a_program_takes_the_build_of_the_form_or_its_own_file() {
        let p = program("0e64f14fae060d04", &[Layout, Lamp], true);
        assert_eq!(p.in_form(Console).path, PathBuf::from("0e64f14fae060d04"));
        assert_eq!(p.in_form(Layout).path, PathBuf::from("0e64f14fae060d04 Layout"));
        assert_eq!(p.in_form(Lamp).path, PathBuf::from("0e64f14fae060d04 Lamp"));
        // a program that is not of the atlas has no such builds
        let other = program("191ecaed66eea3b1", &[], true);
        assert!(std::ptr::eq(other.in_form(Lamp), &other) && std::ptr::eq(other.in_form(Layout), &other));
    }
}
