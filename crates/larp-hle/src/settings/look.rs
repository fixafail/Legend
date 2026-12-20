//! The settings menu's new look: which tab and section a row is in, what a
//! press does there, and what the picture is to show of it ([`View`]). The
//! rows, their values and what changing them does are the menu's
//! (`super::menu`). The tabs, the rows and their handling follow Darner's F1
//! menu; how it all looks is Legend[FAC]'s own (`draw`), painted by a thread
//! of its own (`painter`) and blended over the game by each pixel's alpha
//! (`larp_gpu::overlay`). M switches to the classic panel; if the picture
//! cannot be painted the classic panel is shown instead.

mod browse;
mod draw;
mod painter;

use std::path::Path;

use larp_game::settings::{Kind, Knob, Page, Target, When};

use crate::modules::gameinput::mouse;

use super::State;
use super::menu::{self, BACK, CONFIRM, DOWN, LEFT, NEXT_PAGE, PREV_PAGE, RESET, RESET_ALL, RIGHT, UP};

/// Where the cursor is in the new look.
#[derive(Default)]
pub(super) struct Place {
    tab: usize,
    /// Per tab: the row picked (an index into the tab's rows).
    row: Vec<usize>,
    /// Per tab, the list's vertical offset in the 1920 × 1080 reference layout.
    scroll: Vec<f32>,
    /// Asking whether to reset the tab's options to their defaults.
    ask_reset: bool,
    /// Choosing a value of the row from its list (Enter opened it): the
    /// value the cursor is on.
    choosing: Option<usize>,
    /// How often the direction held has repeated: a long slider goes faster.
    pub(super) run: u32,
    /// The folder a look is saved to or loaded from, while that is open.
    browser: Option<browse::Browser>,
    /// The look being written to its file or read from it.
    work: Option<browse::Work>,
    /// The game's own picture is shown, to compare.
    comparing: bool,
    /// The last input came from a pad: its buttons are shown at the foot.
    pub(super) pad: bool,
}

/// Nothing asked and nothing being chosen any more: the menu closes or changes its style.
pub(super) fn leave(s: &mut State) {
    s.menu.look.choosing = None;
    s.menu.look.ask_reset = false;
    (s.menu.look.browser, s.menu.look.work) = (None, None);
    compare(s, false);
}

/// A row of a tab: an option (an index into the state's) or the menu's style.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(super) enum Item {
    Opt(usize),
    Style,
    Console,
    See,
    /// The size of the new look's text.
    Text,
    /// NVIDIA's shader heap.
    Heap,
    /// One of `super::extra::STARTS`.
    Start(usize),
    /// Writes every F10 setting to a shareable `.ini` (`super::share`).
    Export,
    /// Reads such a file, chosen in a dialog, and applies it.
    Import,
    /// The look from a `.cube` file laid over the picture (`crate::cube`).
    Lut,
    /// The colours of one's own saved to a file, and loaded from one.
    SaveLook,
    LoadLook,
    /// The game's own picture for a moment.
    Compare,
    /// Starts the game again (two presses).
    Restart,
    /// Ends the game (two presses).
    Quit,
    /// Keyboard driving.
    KeyboardDriving,
}

struct Section {
    title: &'static str,
    items: Vec<Item>,
}

struct Tab {
    name: &'static str,
    sections: Vec<Section>,
}

/// The tested options' places: tab, then its sections and their keys. A
/// key that is not an option is passed over; `*style` is the menu's style.
const LAYOUT: &[(&str, &[(&str, &[&str])])] = &[
    (
        "look.tab.display",
        &[
            ("look.section.output", &["*console", "+display_mode", "resolution", "frame_rate", "sync_interval"]),
            ("look.section.image", &["gamma", "exposure"]),
            ("look.section.language", &["language"]),
            ("look.section.output", &["+stretch"]),
            ("look.section.menu", &["*style", "*see", "*text", "*export", "*import", "*restart", "*quit"]),
        ],
    ),
    (
        "look.tab.controls",
        &[
            ("look.section.mouse", &["+sensitivity", "+invert_y", "+wheel_invert"]),
            ("look.section.camera", &["first_person", "+vehicle_auto_center"]),
            ("look.section.vehicle", &["*keyboard_driving"]),
            ("look.section.pad", &["+controls", "+prompts", "+ds_triggers", "+ds_trigger_strength", "+ds_lightbar", "+ds_haptics", "+haptics_gain"]),
        ],
    ),
    (
        PANELS,
        &[
            ("look.section.indicators", &["+advisor"]),
            (
                "look.section.panels",
                &["+panel_shown", "+perf_overlay", "+panel_corner", "+panel_scale", "+panel_opacity", "+panel_color"],
            ),
            ("look.section.panel_small", &["+panel_small_detail"]),
        ],
    ),
    (
        "look.tab.memory",
        &[("look.section.memory", &["+stream_budget", "+card_budget", "*heap", "nvapi_cvv"])],
    ),
    (
        "look.tab.upscaling",
        &[
            ("look.section.upscaler", &["upscaler", "scaling_mode", "upscaler_mode", "upscaler_sharpening"]),
            ("look.section.detail", &["taa", "texture_detail", "+graphics_preset"]),
        ],
    ),
    (
        COLOURS,
        &[
            ("look.section.looks", &["*lut", "color_lut_strength", "*compare", "*save_look", "*load_look"]),
            (
                "look.section.light",
                &[
                    "color_exposure",
                    "gamma",
                    "color_brightness",
                    "color_contrast",
                    "color_shadows",
                    "color_midtones",
                    "color_highlights",
                    "color_local_exposure",
                ],
            ),
            ("look.section.colour", &["color_saturation", "color_temperature", "color_tint", "color_weather_look"]),
            ("look.section.sharp", &["upscaler_sharpening"]),
            ("look.section.lens", &["fx_bloom", "fx_lens_flares", "fx_depth_of_field", "fx_film_grain", "fx_vignette"]),
        ],
    ),
    (
        "look.tab.frames",
        &[
            ("look.section.generation", &["frame_generation", "frame_generator", "+fg_backend"]),
            ("look.section.compat", &["+mfg_unlocker"]),
            ("look.section.latency", &["reflex"]),
            ("look.section.blur", &["motion_blur", "motion_blur_limit", "motion_blur_scale"]),
        ],
    ),
];

/// The tab whose options change the game's picture: at the side only, and what a look is.
const COLOURS: &str = "look.tab.colour";
/// At the side as well: its panels are seen over the game as they change.
const PANELS: &str = "look.tab.hud";

/// The options a look is made of.
fn colours(s: &State) -> Vec<usize> {
    LAYOUT
        .iter()
        .filter(|tab| tab.0 == COLOURS)
        .flat_map(|tab| tab.1.iter().flat_map(|section| section.1))
        .filter_map(|key| s.opts.iter().position(|o| o.def.key == *key))
        .collect()
}

/// The untested options' tabs, by their keys.
const UNTESTED_TABS: [&str; 4] = ["look.tab.quality", "look.tab.shadows", "look.tab.textures", "look.tab.water"];

fn untested_tab(key: &str) -> usize {
    if key.contains("shadow") || key.starts_with("rt_") {
        1
    } else if key.starts_with("water") || key.starts_with("volumetrics") {
        3
    } else if key.starts_with("tex_")
        || key.contains("lod")
        || key.contains("texture")
        || key.contains("mip")
        || key.contains("cull")
        || key.contains("decoration")
        || key == "object_detail_distance"
    {
        2
    } else {
        0
    }
}

/// The tabs with the options there are, every option in one of them.
fn tabs(s: &State) -> Vec<Tab> {
    let find = |key: &str| s.opts.iter().position(|o| o.def.key == key);
    let mut placed = vec![false; s.opts.len()];
    let mut tabs: Vec<Tab> = LAYOUT
        .iter()
        .map(|(name, sections)| Tab {
            name,
            sections: sections
                .iter()
                .map(|(title, keys)| Section {
                    title,
                    items: keys
                        .iter()
                        .filter_map(|&k| {
                            if k == "*style" {
                                return Some(Item::Style);
                            }
                            if k == "*see" {
                                return Some(Item::See);
                            }
                            if k == "*text" {
                                return Some(Item::Text);
                            }
                            if k == "*heap" {
                                return Some(Item::Heap);
                            }
                            if k == "*restart" {
                                return Some(Item::Restart);
                            }
                            if k == "*quit" {
                                return Some(Item::Quit);
                            }
                            if k == "*export" {
                                return Some(Item::Export);
                            }
                            if k == "*import" {
                                return Some(Item::Import);
                            }
                            match k {
                                "*lut" => return Some(Item::Lut),
                                "*compare" => return Some(Item::Compare),
                                "*save_look" => return Some(Item::SaveLook),
                                "*load_look" => return Some(Item::LoadLook),
                                _ => {}
                            }
                            if k == "*keyboard_driving" {
                                return Some(Item::KeyboardDriving);
                            }
                            if let Some(key) = k.strip_prefix('+') {
                                return super::extra::start(key).map(Item::Start);
                            }
                            if k == "*console" {
                                return Some(Item::Console);
                            }
                            let o = find(k).filter(|&o| s.opts[o].def.page == Page::Picture)?;
                            placed[o] = true;
                            Some(Item::Opt(o))
                        })
                        .collect(),
                })
                .collect(),
        })
        .collect();
    // Tested options this layout does not name: under "Other" in the first tab.
    let other: Vec<Item> = (0..s.opts.len())
        .filter(|&o| !placed[o] && s.opts[o].def.page == Page::Picture)
        .map(Item::Opt)
        .collect();
    tabs[0].sections.push(Section { title: "look.section.other", items: other });
    let mut untested: Vec<Vec<Item>> = vec![Vec::new(); UNTESTED_TABS.len()];
    for (o, opt) in s.opts.iter().enumerate() {
        if opt.def.page == Page::Untested {
            untested[untested_tab(opt.def.key)].push(Item::Opt(o));
        }
    }
    for (name, items) in UNTESTED_TABS.iter().zip(untested) {
        tabs.push(Tab { name, sections: vec![Section { title: "look.section.untested", items }] });
    }
    for t in &mut tabs {
        t.sections.retain(|s| !s.items.is_empty());
    }
    tabs.retain(|t| !t.sections.is_empty());
    tabs
}

fn rows(tab: &Tab) -> Vec<Item> {
    tab.sections.iter().flat_map(|s| s.items.iter().copied()).collect()
}

fn t(key: &str) -> &str {
    larp_core::i18n::text(key)
}

/// How many values a row has and the index of the one it has, in the order
/// the help lists them; none for a row whose value is not chosen here.
fn values_of(s: &State, item: &Item) -> Option<(usize, usize)> {
    match *item {
        Item::Opt(o) if s.opts[o].env.is_none() && zero(&s.opts[o]).is_none() => Some((s.opts[o].def.choices.len() + 1, menu::index(s.opts[o].wanted))),
        Item::Style => Some((2, usize::from(menu::classic(s)))),
        Item::Text => Some((TEXTS.len(), TEXTS.iter().position(|t| t.0 == text_size(s).0).unwrap_or(0))),
        Item::Heap => {
            let now = super::extra::asked().or(super::extra::heap().flatten());
            Some((super::extra::HEAPS.len(), super::extra::HEAPS.iter().position(|&mb| Some(mb) == now).unwrap_or(0)))
        }
        Item::Start(i) if !super::extra::fixed(i) => Some((super::extra::STARTS[i].values.len(), super::extra::current(s, i))),
        Item::See => Some((menu::SEES.len(), menu::SEES.iter().position(|&v| v == menu::see(s)).unwrap_or(0))),
        Item::Console if !menu::console_fixed() => Some((2, usize::from(menu::series_s(s)))),
        Item::KeyboardDriving => Some((2, usize::from(mouse::keyboard_driving_wanted()))),
        // (The last one opens the folders.)
        Item::Lut => {
            let (looks, now) = luts(s);
            Some((looks.len() + 1, now))
        }
        _ => None,
    }
}

/// The row given its value `to`, an index as [`values_of`] counts.
fn set_to(s: &mut State, item: Item, to: usize) {
    match item {
        Item::Opt(o) => {
            if menu::index(s.opts[o].wanted) != to {
                menu::change(s, o, menu::pick(to));
            }
        }
        Item::Style => {
            if (to == 1) != menu::classic(s) {
                menu::switch_style(s);
            }
        }
        Item::Text => menu::set_value(s, "text", (to != 0).then_some(TEXTS[to].0)),
        Item::Heap => {
            let mb = super::extra::HEAPS[to];
            let now = super::extra::asked().or(super::extra::heap().flatten());
            if Some(mb) != now && !super::extra::set_heap(mb) {
                s.menu.note = Some(t("look.heap.refused").to_owned());
            }
        }
        Item::Start(i) => {
            if super::extra::current(s, i) != to {
                super::extra::set(s, i, to);
            }
        }
        Item::See => menu::set_see(s, menu::SEES[to]),
        Item::Console => {
            if (to == 1) != menu::series_s(s) {
                menu::switch_console(s);
            }
        }
        Item::KeyboardDriving => menu::set_keyboard_driving(s, to != 0),
        Item::Lut => match luts(s).0.into_iter().nth(to) {
            Some(look) => pick_lut(s, look),
            None => browse(s, browse::Purpose::PickLut),
        },
        Item::Compare => compare(s, to != 0),
        Item::Restart | Item::Quit | Item::Export | Item::Import | Item::SaveLook | Item::LoadLook => {}
    }
}

/// Where the game's own value is among an option's choices, if the option is a slider: it
/// shows as 0 there.
fn zero(opt: &super::Opt) -> Option<usize> {
    let own = match opt.def.target {
        Target::Colour(_) if opt.def.choices.len() == 1 => return None,
        Target::Colour(_) | Target::Exposure | Target::Sharpening => 0.0,
        // (Its block says which it is once the game has applied it; 15 is gamma 2.4.)
        Target::Field { at: 0x490, kind: Kind::U32 } => opt.title.unwrap_or(15.0),
        _ => return None,
    };
    opt.def.choices.iter().position(|c| (c.value - own).abs() < 1e-4)
}

/// A slider's place: the index of the choice it is at.
fn at(opt: &super::Opt, zero: usize) -> usize {
    opt.wanted.unwrap_or(zero)
}

/// What a slider shows: 0 for the game's own, else how far to which side.
fn shown(opt: &super::Opt, zero: usize) -> String {
    let at = at(opt, zero);
    let value = opt.def.choices[at].value;
    match opt.def.target {
        _ if at == zero => "0".to_owned(),
        Target::Sharpening => format!("{:.0}", value * 100.0),
        Target::Colour(Knob::LutStrength) => format!("{value}"),
        Target::Exposure => format!("{value:+}"),
        Target::Field { .. } => format!("{:+}", at as i64 - zero as i64),
        _ => format!("{value:+}"),
    }
}

/// What a slider's value is in the game's own measure.
fn meaning(opt: &super::Opt, zero: usize) -> Option<String> {
    let value = opt.def.choices[at(opt, zero)].value;
    match opt.def.target {
        Target::Colour(knob) => crate::picture::meaning(knob, value as i32),
        Target::Exposure => Some(format!("{value:+.2} EV")),
        Target::Field { .. } => Some(format!("{:.2}", value * 0.0533 + 1.6)),
        _ => None,
    }
}

/// The slider `o` one press further; a long one takes larger steps the longer it is held.
fn push(s: &mut State, o: usize, back: bool) {
    let Some(zero) = zero(&s.opts[o]) else { return };
    let last = s.opts[o].def.choices.len() - 1;
    let step = match s.menu.look.run {
        run if last < LONG || run < 8 => 1,
        run if run < 24 => 2,
        _ => 5,
    };
    let now = at(&s.opts[o], zero);
    let mut to = if back { now.saturating_sub(step) } else { (now + step).min(last) };
    // Held, it stops for nothing but the game's own value, which is easy to miss.
    if (now < zero && to > zero) || (now > zero && to < zero) {
        to = zero;
    }
    menu::slide(s, o, (to != zero).then_some(to));
}

/// A slider of more steps than this is a long one.
const LONG: usize = 60;

/// Whether the row picked is a long slider (the menu then repeats a held direction faster).
pub(super) fn on_long_slider(s: &State) -> bool {
    let place = &s.menu.look;
    if place.browser.is_some() || place.ask_reset {
        return false;
    }
    let tabs = tabs(s);
    let Some(tab) = tabs.get(place.tab) else { return false };
    let row = place.row.get(place.tab).copied().unwrap_or(0);
    matches!(rows(tab).get(row), Some(&Item::Opt(o)) if zero(&s.opts[o]).is_some() && s.opts[o].def.choices.len() > LONG)
}

/// Shows the game's own picture (`on`), or the one set; nothing set is lost.
fn compare(s: &mut State, on: bool) {
    if std::mem::replace(&mut s.menu.look.comparing, on) == on {
        return;
    }
    crate::picture::compare(on);
    for o in colours(s) {
        let opt = &mut s.opts[o];
        // (Gamma goes through the title's settings, sharpening is the layer's; the rest is done.)
        if opt.env.is_some() || opt.wanted.is_none() || matches!(opt.def.target, Target::Colour(_)) {
            continue;
        }
        let to = if on { None } else { opt.wanted };
        if opt.def.target.in_block() {
            opt.queued = Some(to);
            super::QUEUED.store(true, std::sync::atomic::Ordering::Release);
        } else {
            super::ours(opt.def.target, to.map(|i| opt.def.choices[i].value));
        }
    }
}

// ---------------------------------------------------- a look from a .cube file

/// The looks the row goes through, none first, and which it is at: those in the folder, and the
/// one chosen if it is another.
fn luts(s: &State) -> (Vec<Option<String>>, usize) {
    let mut looks = vec![None];
    looks.extend(crate::cube::listed().iter().cloned().map(Some));
    let same = |a: &Option<String>| matches!((a, &s.lut), (Some(a), Some(b)) if a.eq_ignore_ascii_case(b));
    let now = match looks.iter().position(same) {
        Some(at) => at,
        None if s.lut.is_some() => {
            looks.push(s.lut.clone());
            looks.len() - 1
        }
        None => 0,
    };
    (looks, now)
}

fn lut_name(look: Option<&str>) -> String {
    look.map_or_else(|| t("menu.choice.off").to_owned(), crate::cube::name_of)
}

/// Why the look chosen does not show, if so.
fn lut_trouble() -> Option<String> {
    if crate::picture::missing(Knob::LutStrength) {
        return Some(t("status.picture.missing").to_owned());
    }
    let why = crate::cube::failed().or_else(larp_gpu::lut::trouble)?;
    Some(larp_core::i18n::format("look.lut.failed", &[&why]))
}

/// Takes a look. Its strength is full if it was 0, so that it is seen, and 0 again without one.
fn pick_lut(s: &mut State, look: Option<String>) {
    compare(s, false);
    let there = look.is_some();
    menu::choose_lut(s, look);
    if let Some(o) = s.opts.iter().position(|o| o.def.target == Target::Colour(Knob::LutStrength)) {
        match s.opts[o].wanted {
            None if there => menu::slide(s, o, Some(s.opts[o].def.choices.len() - 1)),
            Some(_) if !there => menu::slide(s, o, None),
            _ => {}
        }
    }
}

// ------------------------------------------------------------------ looks

/// Where looks of one's own are kept: beside the settings file.
fn looks_folder(s: &State) -> std::path::PathBuf {
    super::share::absolute_clean(&s.path.with_file_name("looks"))
}

fn browse(s: &mut State, purpose: browse::Purpose) {
    let folder = match (purpose, &s.lut) {
        (browse::Purpose::PickLut, Some(own)) if crate::cube::is_elsewhere(own) => Path::new(own).parent().unwrap_or(Path::new("")).to_owned(),
        (browse::Purpose::PickLut, _) => super::share::absolute_clean(crate::cube::folder()),
        _ => looks_folder(s),
    };
    s.menu.look.browser = Some(browse::Browser::open(purpose, folder));
}

/// Whether a folder or a look being read has come in since.
pub(super) fn news(s: &mut State) -> bool {
    let looks = crate::cube::news();
    if looks {
        // (The list chosen from may be another one now.)
        s.menu.look.choosing = None;
    }
    let done = match s.menu.look.work.as_ref().and_then(browse::Work::done) {
        Some(done) => {
            let file = s.menu.look.work.take().map(|w| w.file).unwrap_or_default();
            finish(s, &file, done);
            true
        }
        None => false,
    };
    s.menu.look.browser.as_mut().is_some_and(browse::Browser::arrived) || looks || done
}

/// Whether the keyboard writes a name.
pub(super) fn typing(s: &State) -> bool {
    !broken() && s.menu.look.browser.as_ref().is_some_and(|b| b.typing)
}

/// The keys down now, for a name being written, or `pad`: one of its buttons that ends it.
/// Whether it changed.
pub(super) fn type_into(s: &mut State, keys: &[u8], pad: bool) -> bool {
    match &mut s.menu.look.browser {
        Some(b) if b.typing && pad => {
            b.named();
            true
        }
        Some(b) if b.typing && !broken() => b.keys(keys),
        _ => false,
    }
}

/// The picture's options as they are, as a look's file has them.
fn look_text(s: &State) -> String {
    let mut entries = vec![super::share::look_entry(s)];
    entries.extend(colours(s).into_iter().map(|o| {
        let opt = &s.opts[o];
        super::share::entry("settings", opt.def.key, opt.wanted.map_or("default", |i| opt.def.choices[i].text))
    }));
    super::share::render(&entries)
}

/// The lines of the look in `file`.
fn read_look(file: &Path) -> Result<browse::Done, String> {
    let bytes = super::presets::read(file).map_err(|e| e.to_string())?;
    super::share::parse(&super::presets::decode(Some(&bytes))).map(browse::Done::Read)
}

/// Writes a look to `file`, over one that is there only if told so (`over`).
fn write_look(file: &Path, text: &str, over: bool) -> Result<browse::Done, String> {
    if file.exists() {
        if !over {
            return Ok(browse::Done::There);
        }
        // Only a file like it is written over: another program's `.ini` is no look.
        read_look(file)?;
    }
    super::presets::replace(file, text.as_bytes()).map_err(|e| e.to_string())?;
    Ok(browse::Done::Saved)
}

/// Takes the picture's options from a look's lines; one they do not name goes back to the
/// game's own.
fn take_look(s: &mut State, lines: &[super::share::Line]) -> Result<(), String> {
    let plan = super::share::plan(lines);
    let options = colours(s);
    if !plan.settings.iter().any(|(o, _)| options.contains(o)) {
        return Err(t("look.browse.no_look").to_owned());
    }
    // (What is loaded is to be seen.)
    compare(s, false);
    // (Read by itself: a look of one's own may name a file elsewhere on this PC, an import never does.)
    let lut = lines.iter().rev().find(|l| l.section == "settings" && l.key == super::LUT_KEY).map(|l| l.value.clone());
    let lut = lut.filter(|l| crate::cube::can_be(l));
    for o in options {
        if s.opts[o].env.is_none() {
            let to = match plan.settings.iter().find(|(i, _)| *i == o) {
                Some((_, pick)) => *pick,
                // (A table the file says no strength for is meant to be seen.)
                None if lut.is_some() && s.opts[o].def.key == super::LUT_STRENGTH => s.opts[o].def.choices.len().checked_sub(1),
                None => None,
            };
            menu::slide(s, o, to);
        }
    }
    menu::choose_lut(s, lut);
    menu::settle(s);
    Ok(())
}

/// The look's file was written or read.
fn finish(s: &mut State, file: &Path, done: Result<browse::Done, String>) {
    let (done, key) = match done {
        Ok(browse::Done::There) => {
            // It is asked whether to write over it, as for one the list has.
            if let Some(b) = &mut s.menu.look.browser {
                b.sure = file.file_name().map(|n| n.to_string_lossy().into_owned());
            }
            return;
        }
        Ok(browse::Done::Saved) => (Ok(()), "look.browse.saved"),
        Ok(browse::Done::Read(lines)) => (take_look(s, &lines), "look.browse.loaded"),
        Err(e) => (Err(e), ""),
    };
    say(s, file, done, key);
}

/// What came of a file picked, for the log and at the menu's foot (`key`: if all is well).
fn say(s: &mut State, file: &Path, done: Result<(), String>, key: &str) {
    println!("settings       look: {} {}", file.display(), done.as_ref().map_or_else(|e| format!("not taken ({e})"), |()| key.rsplit('.').next().unwrap_or("").to_owned()));
    s.menu.note = Some(match done {
        Ok(()) => {
            s.menu.look.browser = None;
            larp_core::i18n::format(key, &[&file.file_stem().unwrap_or_default().to_string_lossy()])
        }
        Err(e) => larp_core::i18n::format("look.browse.failed", &[&e]),
    });
}

/// A press while the browser is open.
fn act_in_browser(s: &mut State, act: u32) {
    if s.menu.look.work.is_some() {
        // (A file on its way: nothing but leaving. One being written is written all the same.)
        if act & BACK != 0 {
            (s.menu.look.browser, s.menu.look.work) = (None, None);
        }
        return;
    }
    let Some(b) = &mut s.menu.look.browser else { return };
    let mut asked = browse::Asked::Nothing;
    if act & UP != 0 {
        b.step(false);
    } else if act & DOWN != 0 {
        b.step(true);
    } else if act & LEFT != 0 {
        b.up();
    } else if act & (CONFIRM | RIGHT) != 0 {
        // (Right goes into a folder, and takes nothing.)
        let folder = matches!(b.entries.get(b.at), Some(browse::Entry::Folder(_)));
        if act & CONFIRM != 0 || folder {
            asked = b.enter();
        }
    } else if act & BACK != 0 {
        asked = browse::Asked::Close;
    }
    let purpose = b.purpose;
    if b.typing {
        b.held(&s.menu.last_vks);
    }
    match asked {
        browse::Asked::Nothing => {}
        browse::Asked::Close => s.menu.look.browser = None,
        browse::Asked::Take(file, over) => match purpose {
            browse::Purpose::SaveLook => {
                let text = look_text(s);
                s.menu.look.work = Some(browse::Work::begin(file, move |file| write_look(file, &text, over)));
            }
            browse::Purpose::LoadLook => s.menu.look.work = Some(browse::Work::begin(file, read_look)),
            browse::Purpose::PickLut => {
                let picked = crate::cube::value_of(&file).map(|look| pick_lut(s, Some(look)));
                say(s, &file, picked.ok_or_else(|| file.display().to_string()), "look.lut.picked");
            }
        },
    }
}

/// The new look's share of a press: `act`, the actions pressed or repeating.
pub(super) fn act_on(s: &mut State, act: u32) {
    let tabs = tabs(s);
    let n = tabs.len();
    s.menu.look.row.resize(n, 0);
    s.menu.look.tab = s.menu.look.tab.min(n - 1);
    let tab = s.menu.look.tab;
    let list = rows(&tabs[tab]);
    let at = s.menu.look.row[tab].min(list.len().saturating_sub(1));
    let asked = s.menu.note.take();
    let armed = asked.as_deref() == Some(t("look.restart.again"));
    if s.menu.look.browser.is_some() {
        act_in_browser(s, act);
        return;
    }
    // Reset the tab? Yes or no, nothing else.
    if s.menu.look.ask_reset {
        if act & CONFIRM != 0 {
            for item in &list {
                if let Item::Opt(o) = *item
                    && s.opts[o].env.is_none()
                {
                    menu::slide(s, o, None);
                }
            }
            if list.contains(&Item::Lut) {
                menu::choose_lut(s, None);
            }
            menu::settle(s);
            s.menu.look.ask_reset = false;
        } else if act & BACK != 0 {
            s.menu.look.ask_reset = false;
        }
        return;
    }
    // Choosing from the row's list: up and down move, Enter takes, back leaves.
    if let Some(k) = s.menu.look.choosing {
        let Some((n, _)) = list.get(at).and_then(|i| values_of(s, i)) else {
            s.menu.look.choosing = None;
            return;
        };
        if act & UP != 0 {
            s.menu.look.choosing = Some((k + n - 1) % n);
        } else if act & DOWN != 0 {
            s.menu.look.choosing = Some((k + 1) % n);
        } else if act & CONFIRM != 0 {
            s.menu.look.choosing = None;
            set_to(s, list[at], k);
        } else if act & BACK != 0 {
            s.menu.look.choosing = None;
        }
        return;
    }
    if act & UP != 0 {
        s.menu.look.row[tab] = (at + list.len() - 1) % list.len();
    } else if act & DOWN != 0 {
        s.menu.look.row[tab] = (at + 1) % list.len();
    } else if act & PREV_PAGE != 0 {
        s.menu.look.tab = (tab + n - 1) % n;
    } else if act & NEXT_PAGE != 0 {
        s.menu.look.tab = (tab + 1) % n;
    } else if act & RESET_ALL != 0 {
        s.menu.look.ask_reset = true;
    } else if act & CONFIRM != 0
        && let Some((n, now)) = list.get(at).and_then(|i| values_of(s, i))
        && n > 2
    {
        s.menu.look.choosing = Some(now);
    } else if act & (LEFT | RIGHT | CONFIRM | RESET) != 0 {
        let back = act & LEFT != 0;
        match list.get(at) {
            Some(Item::Export) => {
                if act & CONFIRM != 0 {
                    s.menu.note = Some(super::share::export(s));
                }
            }
            Some(Item::Import) => {
                if act & CONFIRM != 0 {
                    s.menu.note = Some(super::share::start_import(s));
                }
            }
            Some(Item::SaveLook) => {
                if act & CONFIRM != 0 {
                    browse(s, browse::Purpose::SaveLook);
                }
            }
            Some(Item::LoadLook) => {
                if act & CONFIRM != 0 {
                    browse(s, browse::Purpose::LoadLook);
                }
            }
            Some(Item::Lut) => {
                let (looks, now) = luts(s);
                let n = looks.len();
                let to = if act & RESET != 0 { 0 } else if back { (now + n - 1) % n } else { (now + 1) % n };
                if to != now {
                    pick_lut(s, looks[to].clone());
                }
            }
            Some(Item::Compare) => {
                let to = act & RESET == 0 && !s.menu.look.comparing;
                compare(s, to);
            }
            Some(Item::Restart) => {
                menu::settle(s);
                if act & CONFIRM != 0 {
                    let note = if !armed {
                        "look.restart.again"
                    } else if super::extra::restart() {
                        "look.quit.ending"
                    } else {
                        "look.restart.failed"
                    };
                    s.menu.note = Some(t(note).to_owned());
                }
            }
            Some(Item::Quit) => {
                menu::settle(s);
                if act & CONFIRM != 0 {
                    super::extra::quit_pressed(s, asked.as_deref());
                }
            }
            Some(Item::Style) => {
                if act & RESET == 0 || menu::classic(s) {
                    menu::switch_style(s);
                }
            }
            Some(Item::Text) => {
                let now = TEXTS.iter().position(|t| t.0 == text_size(s).0).unwrap_or(0);
                let n = TEXTS.len();
                let to = if act & RESET != 0 { 0 } else if back { (now + n - 1) % n } else { (now + 1) % n };
                menu::set_value(s, "text", (to != 0).then_some(TEXTS[to].0));
            }
            Some(Item::Heap) => {
                if act & RESET == 0 {
                    let now = super::extra::asked().or(super::extra::heap().flatten());
                    let to = match now {
                        Some(1024) if !back => 2048,
                        Some(2048) if back => 1024,
                        Some(mb @ (1024 | 2048)) => mb,
                        _ => if back { 2048 } else { 1024 },
                    };
                    if Some(to) != now && !super::extra::set_heap(to) {
                        s.menu.note = Some(t("look.heap.refused").to_owned());
                    }
                }
            }
            Some(&Item::Start(i)) if super::extra::STARTS[i].key == "graphics_preset" => {
                if act & CONFIRM != 0 {
                    super::extra::toggle_performance_preset(s);
                } else if act & RIGHT != 0 {
                    super::extra::apply_performance_preset(s);
                } else if act & (RESET | LEFT) != 0 {
                    super::extra::restore_performance_preset(s);
                }
            }
            Some(&Item::Start(i)) if super::extra::fixed(i) => {
                s.menu.note = Some(t("look.start.fixed").to_owned());
            }
            Some(&Item::Start(i)) => {
                let n = super::extra::STARTS[i].values.len();
                let now = super::extra::current(s, i);
                let to = if act & RESET != 0 { 0 } else if back { (now + n - 1) % n } else { (now + 1) % n };
                super::extra::set(s, i, to);
            }
            Some(Item::See) => {
                let now = menu::SEES.iter().position(|&v| v == menu::see(s)).unwrap_or(2);
                let count = menu::SEES.len();
                let to = if act & RESET != 0 {
                    menu::SEE_DEFAULT
                } else {
                    menu::SEES[if back { (now + count - 1) % count } else { (now + 1) % count }]
                };
                menu::set_see(s, to);
            }
            Some(Item::Console) if menu::console_fixed() => {
                s.menu.note = Some(t("look.console.cli").to_owned());
            }
            Some(Item::Console) => {
                if act & RESET == 0 || menu::series_s(s) {
                    menu::switch_console(s);
                }
            }
            Some(Item::KeyboardDriving) => {
                let now = usize::from(mouse::keyboard_driving_wanted());
                let to = if act & RESET != 0 { 0 } else { 1 - now };
                if to != now {
                    menu::set_keyboard_driving(s, to != 0);
                }
            }
            Some(&Item::Opt(o)) => match s.opts[o].def.env.filter(|_| s.opts[o].env.is_some()) {
                Some(var) => s.menu.note = Some(larp_core::i18n::format("menu.note.fixed_by_env", &[&var])),
                None if zero(&s.opts[o]).is_some() => {
                    // What is changed is to be seen.
                    compare(s, false);
                    if act & RESET != 0 {
                        menu::slide(s, o, None);
                    } else if act & (LEFT | RIGHT) != 0 {
                        push(s, o, back);
                    }
                }
                None if act & RESET != 0 => menu::change(s, o, None),
                None => {
                    compare(s, false);
                    let count = s.opts[o].def.choices.len() + 1;
                    let now = menu::index(s.opts[o].wanted);
                    let next = if back { (now + count - 1) % count } else { (now + 1) % count };
                    menu::change(s, o, menu::pick(next));
                }
            },
            None => {}
        }
    } else if act & BACK != 0 {
        menu::close(s);
    }
}

/// When a change of a row acts, as its pill says.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Badge {
    Live,
    Restart,
}

impl Badge {
    fn of(when: When) -> Badge {
        match when {
            When::Now | When::Reset => Badge::Live,
            When::Start(_) => Badge::Restart,
        }
    }
}

/// A row's control at the right of the list.
#[derive(Clone, Copy, PartialEq, Debug)]
enum Control {
    /// Off or on, as a switch.
    Switch(bool),
    /// One of a list of `of`: the value, its place ("2 / 5") and both arrows.
    Choice { at: Option<usize>, of: usize },
    /// Somewhere along a track, both as shares of it; `zero` is where the
    /// game's own value is.
    Slider { at: f32, zero: f32 },
}

/// A line of the list as it is laid out.
#[derive(Clone)]
enum Line {
    Heading(String),
    Row { label: String, value: String, control: Control, dim: bool, pending: bool, badge: Option<Badge> },
}

impl Line {
    /// A row with nothing special about it: `value`, the `at`th of `of`.
    fn row(label: &str, value: String, (at, of): (Option<usize>, usize), badge: Option<Badge>) -> Line {
        Line::Row { label: label.to_owned(), value, control: Control::Choice { at, of }, dim: false, pending: false, badge }
    }
}

#[derive(Clone)]
struct ListLayout {
    bounds: Vec<(f32, f32)>,
    scroll: f32,
}

impl ListLayout {
    fn new(frame: &draw::Frame, lines: &[Line], picked: usize, previous: f32) -> Self {
        let bounds = frame.bounds(lines);
        let (top, bottom) = frame.lines();
        let end = bounds.last().map_or(top, |b| b.1);
        let mut scroll = previous.clamp(0.0, (end - bottom).max(0.0));
        if let Some(&(start, end)) = bounds.get(picked) {
            // Keep a section heading with its first row when scrolling back up.
            let start = if picked > 0 && matches!(lines[picked - 1], Line::Heading(_)) {
                bounds[picked - 1].0
            } else {
                start
            };
            scroll = scroll.clamp(end - bottom, start - top);
        }
        Self { bounds, scroll }
    }
}

/// What the picture shows, read from the state under its lock, so that the
/// painting (at the present) needs nothing of it.
#[derive(Clone)]
struct View {
    /// A panel at the side only: the tab's options change the picture.
    compact: bool,
    title: String,
    tabs: Vec<String>,
    tab: usize,
    lines: Vec<Line>,
    layout: ListLayout,
    picked: usize,
    help_title: String,
    help_text: String,
    /// The pill of the row picked.
    badge: Option<Badge>,
    options: Vec<(String, bool)>,
    /// The option the cursor is on while a value is chosen from the list.
    choosing: Option<usize>,
    notes: Vec<String>,
    foot_note: Option<String>,
    pad: bool,
    ask_reset: bool,
    see: u8,
    /// The text's own scale (letters and button prompts, not the layout).
    text: f32,
    words: Words,
}

/// The look's own words in the language shown.
#[derive(Clone)]
struct Words {
    live: String,
    restart: String,
    options: String,
    buttons: Vec<(String, char)>,
    reset_title: String,
    reset_text: String,
    yes: String,
    no: String,
}

/// The sizes of the new look's text: kept value, message key, scale (as Darner's).
const TEXTS: [(&str, &str, f32); 4] =
    [("small", "look.text.small", 1.0), ("medium", "look.text.medium", 1.12), ("large", "look.text.large", 1.25), ("xlarge", "look.text.xlarge", 1.4)];

fn text_size(s: &State) -> (&'static str, &'static str, f32) {
    let kept = menu::value(s, "text");
    TEXTS.iter().copied().find(|t| Some(t.0) == kept.as_deref()).unwrap_or(TEXTS[0])
}

/// The text size kept in the menu's file, by its name (`small` when none).
pub(super) fn text_name(s: &State) -> &'static str {
    text_size(s).0
}

/// The names of the text sizes, the default first.
pub(super) fn text_names() -> Vec<&'static str> {
    TEXTS.iter().map(|t| t.0).collect()
}

/// When a start option's change acts: some are read anew while the game runs.
fn start_badge(key: &str) -> Badge {
    let live = matches!(
        key,
        "display_mode"
            | "graphics_preset"
            | "ds_trigger_strength"
            | "ds_lightbar"
            | "haptics_gain"
            | "sensitivity"
            | "invert_y"
            | "wheel_invert"
    ) || key.starts_with("panel_")
        || (key == "ds_haptics" && crate::modules::gameinput::dualsense_haptics_live())
        || (key == "vehicle_auto_center" && crate::vehicle::auto_center_hook_active());
    if live { Badge::Live } else { Badge::Restart }
}

fn heap_name(mb: Option<u32>) -> String {
    match mb {
        Some(mb) => format!("{mb} MiB"),
        None => format!("512 MiB ({})", t("look.heap.driver_default")),
    }
}

fn console_name(series_s: bool) -> &'static str {
    if series_s { "Xbox Series S" } else { "Xbox Series X" }
}

fn view(s: &mut State) -> View {
    const LIVE: Option<Badge> = Some(Badge::Live);
    let tabs = tabs(s);
    let tab = s.menu.look.tab.min(tabs.len() - 1);
    let list = rows(&tabs[tab]);
    let at = s.menu.look.row.get(tab).copied().unwrap_or(0).min(list.len().saturating_sub(1));
    let style_words = [t("look.menu_style.new").to_owned(), t("look.menu_style.classic").to_owned()];
    let console_words = [console_name(false).to_owned(), console_name(true).to_owned()];
    let mut lines = Vec::new();
    let mut picked = 0;
    let mut n = 0;
    let mut pending_any = false;
    for section in &tabs[tab].sections {
        lines.push(Line::Heading(t(section.title).to_uppercase()));
        for item in &section.items {
            if n == at {
                picked = lines.len();
            }
            n += 1;
            lines.push(match *item {
                Item::Style => {
                    let classic = usize::from(menu::classic(s));
                    Line::row(t("look.menu_style.label"), style_words[classic].clone(), (Some(classic), 2), LIVE)
                }
                Item::Export => Line::row(t("look.share.export.label"), t("look.share.export.value").to_owned(), (None, 1), None),
                Item::Lut => {
                    let (looks, now) = luts(s);
                    Line::Row {
                        label: t("look.lut.label").to_owned(),
                        value: lut_name(looks[now].as_deref()),
                        control: Control::Choice { at: Some(now), of: looks.len() },
                        dim: s.lut.is_some() && lut_trouble().is_some(),
                        pending: false,
                        badge: LIVE,
                    }
                }
                Item::SaveLook => Line::row(t("look.save_look.label"), t("look.save_look.value").to_owned(), (None, 1), None),
                Item::LoadLook => Line::row(t("look.load_look.label"), t("look.load_look.value").to_owned(), (None, 1), None),
                Item::Compare => {
                    let on = s.menu.look.comparing;
                    Line::Row {
                        label: t("look.compare.label").to_owned(),
                        value: t(if on { "menu.choice.on" } else { "menu.choice.off" }).to_owned(),
                        control: Control::Switch(on),
                        dim: false,
                        pending: false,
                        badge: LIVE,
                    }
                }
                Item::Import => Line::row(t("look.share.import.label"), t("look.share.import.value").to_owned(), (None, 1), None),
                Item::Restart => Line::row(t("look.restart.label"), t("look.restart.value").to_owned(), (None, 1), None),
                Item::Quit => Line::row(t("look.quit.label"), t("look.quit.value").to_owned(), (None, 1), None),
                Item::KeyboardDriving => {
                    let on = mouse::keyboard_driving_wanted();
                    // (Never pending a restart: it applies at once, or this build does not have it.)
                    Line::Row {
                        label: t("controls.keyboard_driving.label").to_owned(),
                        value: t(if on { "menu.choice.on" } else { "menu.choice.off" }).to_owned(),
                        control: Control::Switch(on),
                        dim: false,
                        pending: false,
                        badge: LIVE,
                    }
                }
                Item::Text => {
                    let (name, key, _) = text_size(s);
                    Line::row(t("look.text.label"), t(key).to_owned(), (TEXTS.iter().position(|x| x.0 == name), TEXTS.len()), LIVE)
                }
                Item::Heap => {
                    let read = super::extra::heap();
                    let pending = super::extra::asked().is_some_and(|a| Some(Some(a)) != read);
                    pending_any |= pending;
                    let shown = super::extra::asked().map(Some).or(read);
                    let at = shown.flatten().and_then(|now| super::extra::HEAPS.iter().position(|&mb| mb == now));
                    Line::Row {
                        label: t("look.heap.label").to_owned(),
                        value: shown.map_or_else(|| t("look.heap.unknown").to_owned(), heap_name),
                        control: Control::Choice { at, of: super::extra::HEAPS.len() },
                        dim: read.is_none(),
                        pending,
                        badge: Some(Badge::Restart),
                    }
                }
                Item::Start(i) => {
                    let o = &super::extra::STARTS[i];
                    let at = super::extra::current(s, i);
                    let off_on = o.values.len() == 2 && o.values.iter().all(|v| v.1.starts_with("menu.choice.o"));
                    Line::Row {
                        label: t(&format!("look.start.{}.label", o.key)).to_owned(),
                        value: super::extra::name(o.values[at].1).to_owned(),
                        control: if off_on {
                            Control::Switch(o.values[at].0 == "1")
                        } else {
                            Control::Choice { at: Some(at), of: o.values.len() }
                        },
                        dim: super::extra::fixed(i),
                        pending: false,
                        badge: Some(start_badge(o.key)),
                    }
                }
                Item::See => {
                    let now = menu::see(s);
                    Line::row(t("look.see.label"), format!("{now} %"), (menu::SEES.iter().position(|&v| v == now), menu::SEES.len()), LIVE)
                }
                Item::Console => {
                    let chosen = menu::series_s(s);
                    let running = crate::console::current() == crate::console::Console::SeriesS;
                    let pending = !menu::console_fixed() && chosen != running;
                    pending_any |= pending;
                    Line::Row {
                        label: t("look.console.label").to_owned(),
                        value: console_words[usize::from(chosen)].clone(),
                        control: Control::Choice { at: Some(usize::from(chosen)), of: 2 },
                        dim: menu::console_fixed(),
                        pending,
                        badge: Some(Badge::Restart),
                    }
                }
                Item::Opt(o) => {
                    let opt = &s.opts[o];
                    let label = menu::setting_label(opt.def).to_owned();
                    match &opt.env {
                        Some((text, _)) => Line::Row {
                            label,
                            value: text.clone(),
                            control: Control::Choice { at: None, of: 1 },
                            dim: true,
                            pending: false,
                            badge: None,
                        },
                        None => {
                            let texts: Vec<&str> = opt.def.choices.iter().map(|c| c.text).collect();
                            let slider = zero(opt);
                            let control = match opt.wanted {
                                Some(i) if texts == ["off", "on"] => Control::Switch(i == 1),
                                // What the game shows by itself, or left out.
                                pick if texts == ["off"] => Control::Switch(pick.is_none()),
                                _ if slider.is_some() => {
                                    let (zero, last) = (slider.unwrap_or(0), (texts.len() - 1).max(1) as f32);
                                    Control::Slider { at: self::at(opt, zero) as f32 / last, zero: zero as f32 / last }
                                }
                                _ => Control::Choice { at: Some(menu::index(opt.wanted)), of: texts.len() + 1 },
                            };
                            let when = opt.when(s.live);
                            let pending = opt.wanted != opt.running && matches!(when, When::Start(_));
                            pending_any |= pending;
                            let value = match (slider, opt.wanted) {
                                (Some(zero), _) => shown(opt, zero),
                                (None, None) if texts == ["off"] => t("menu.choice.original").to_owned(),
                                _ => with_size(s, opt, opt.wanted, opt.display_text(opt.wanted)),
                            };
                            Line::Row { label, value, control, dim: unused(s, opt), pending, badge: out_of_reach(opt).is_none().then(|| Badge::of(when)) }
                        }
                    }
                }
            });
        }
    }
    let (mut help_title, mut help_text, mut options, mut notes) = match list.get(at) {
        Some(Item::Style) => (
            t("look.menu_style.label").to_owned(),
            t("look.menu_style.about").to_owned(),
            vec![(style_words[0].clone(), !menu::classic(s)), (style_words[1].clone(), menu::classic(s))],
            Vec::new(),
        ),
        Some(Item::Export) => (
            t("look.share.export.label").to_owned(),
            larp_core::i18n::format("look.share.export.about", &[&super::share::FILE_NAME]),
            Vec::new(),
            vec![t("look.share.effect").to_owned()],
        ),
        Some(Item::Lut) => {
            let (looks, now) = luts(s);
            let mut options: Vec<_> = looks.iter().enumerate().map(|(i, look)| (lut_name(look.as_deref()), i == now)).collect();
            options.push((t("look.lut.other").to_owned(), false));
            let mut notes: Vec<_> = lut_trouble().into_iter().collect();
            notes.push(format!("\t{}", super::share::absolute_clean(crate::cube::folder()).display()));
            (t("look.lut.label").to_owned(), t("look.lut.about").to_owned(), options, notes)
        }
        Some(Item::SaveLook) => (
            t("look.save_look.label").to_owned(),
            t("look.save_look.about").to_owned(),
            Vec::new(),
            vec![format!("\t{}", looks_folder(s).display())],
        ),
        Some(Item::LoadLook) => (
            t("look.load_look.label").to_owned(),
            t("look.load_look.about").to_owned(),
            Vec::new(),
            vec![format!("\t{}", looks_folder(s).display())],
        ),
        Some(Item::Compare) => (
            t("look.compare.label").to_owned(),
            t("look.compare.about").to_owned(),
            Vec::new(),
            Vec::new(),
        ),
        Some(Item::Import) => (
            t("look.share.import.label").to_owned(),
            t("look.share.import.about").to_owned(),
            Vec::new(),
            vec![t("look.share.effect").to_owned()],
        ),
        Some(Item::Restart) => (
            t("look.restart.label").to_owned(),
            t("look.restart.about").to_owned(),
            Vec::new(),
            Vec::new(),
        ),
        Some(Item::Quit) => (
            t("look.quit.label").to_owned(),
            t("look.quit.about").to_owned(),
            Vec::new(),
            Vec::new(),
        ),
        Some(Item::KeyboardDriving) => (
            t("controls.keyboard_driving.label").to_owned(),
            t("controls.about.keyboard_driving").to_owned(),
            vec![
                (t("menu.choice.off").to_owned(), !mouse::keyboard_driving_wanted()),
                (t("menu.choice.on").to_owned(), mouse::keyboard_driving_wanted()),
            ],
            Vec::new(),
        ),
        Some(Item::Text) => (
            t("look.text.label").to_owned(),
            t("look.text.about").to_owned(),
            TEXTS.iter().map(|x| (t(x.1).to_owned(), x.0 == text_size(s).0)).collect(),
            Vec::new(),
        ),
        Some(Item::Heap) => {
            let read = super::extra::heap();
            let mut notes = vec![t("look.heap.admin").to_owned()];
            if read.is_none() {
                notes.push(t("look.heap.unknown").to_owned());
            }
            if let Some(a) = super::extra::asked() {
                notes.push(format!("\t{}", larp_core::i18n::format("look.heap.asked", &[&heap_name(Some(a))])));
            }
            (
                t("look.heap.label").to_owned(),
                t("look.heap.about").to_owned(),
                super::extra::HEAPS.iter().map(|&mb| (heap_name(Some(mb)), read == Some(Some(mb)))).collect(),
                notes,
            )
        }
        Some(&Item::Start(i)) => {
            let o = &super::extra::STARTS[i];
            let at = super::extra::current(s, i);
            let mut notes = match start_badge(o.key) {
                Badge::Live => Vec::new(),
                Badge::Restart => vec![t("look.console.next").to_owned()],
            };
            if super::extra::fixed(i) {
                notes.push(larp_core::i18n::format("look.start.fixed_by", &[&o.first.unwrap_or("")]));
            }
            if o.key == "panel_corner" && !larp_gpu::overlay::panels::sides().0 {
                notes.push(t("look.start.panel_corner.meanwhile").to_owned());
            }
            (
                t(&format!("look.start.{}.label", o.key)).to_owned(),
                t(&format!("look.start.{}.about", o.key)).to_owned(),
                o.values.iter().enumerate().map(|(j, v)| (super::extra::name(v.1).to_owned(), j == at)).collect(),
                notes,
            )
        }
        Some(Item::See) => (
            t("look.see.label").to_owned(),
            t("look.see.about").to_owned(),
            menu::SEES.iter().map(|&v| (format!("{v} %"), v == menu::see(s))).collect(),
            Vec::new(),
        ),
        Some(Item::Console) => {
            let chosen = menu::series_s(s);
            let running = crate::console::current() == crate::console::Console::SeriesS;
            let mut notes = vec![t("look.console.next").to_owned()];
            if menu::console_fixed() {
                notes.push(t("look.console.cli").to_owned());
            }
            notes.push(format!("\t{}", larp_core::i18n::format("menu.status.this_run", &[&console_name(running)])));
            (
                t("look.console.label").to_owned(),
                t("look.console.about").to_owned(),
                vec![(console_words[0].clone(), !chosen), (console_words[1].clone(), chosen)],
                notes,
            )
        }
        Some(&Item::Opt(o)) => {
            let opt = &s.opts[o];
            // The default named for whose it is: the game's or the layer's.
            let layer = opt.def.target.layer_default().is_some();
            let short = larp_core::i18n::text(if layer { "menu.value.default" } else { "menu.value.title" });
            let shown = opt.display_text(None);
            let whose = t(if layer { "look.default.layer_name" } else { "look.default.title_name" });
            // "Default (Larp): DLSS ...", the value known after a colon.
            let detail = shown.strip_prefix(short).map(str::trim).and_then(|d| d.strip_prefix('(')).and_then(|d| d.strip_suffix(')'));
            let default_text = match detail {
                Some(d) if !d.is_empty() => format!("{whose}: {d}"),
                _ => whose.to_owned(),
            };
            let slider = zero(opt);
            // (A slider's values are not listed: the row shows where it is.)
            let mut options = match slider {
                Some(_) => Vec::new(),
                None => vec![(with_size(s, opt, None, default_text), opt.wanted.is_none())],
            };
            if slider.is_none() {
                options.extend((0..opt.def.choices.len()).map(|i| (with_size(s, opt, Some(i), opt.display_text(Some(i))), opt.wanted == Some(i))));
            }
            let mut notes: Vec<_> = out_of_reach(opt).filter(|key| *key != "status.picture.missing").map(|key| t(key).to_owned()).into_iter().collect();
            if let Some(meant) = slider.and_then(|zero| meaning(opt, zero)) {
                notes.push(larp_core::i18n::format("look.slider.now", &[&meant]));
            }
            if matches!(opt.def.key, "scaling_mode" | "upscaler_mode") {
                let (w, h) = output_size(s);
                notes.push(larp_core::i18n::format("look.res.output", &[&format!("{w} × {h}")]));
                if unused(s, opt) {
                    notes.push(t(if opt.def.key == "scaling_mode" { "look.res.unused_upscaler" } else { "look.res.needs_upscaler" }).to_owned());
                }
            }
            match (&opt.env, opt.def.env) {
                (Some((text, _)), Some(var)) => notes.push(larp_core::i18n::format("menu.effect.env", &[&var, text])),
                _ => {
                    let when = opt.when(s.live);
                    let soon = matches!(when, When::Now | When::Reset);
                    let running = if opt.wanted != opt.running && !soon {
                        larp_core::i18n::format("menu.status.this_run", &[&opt.display_text(opt.running)])
                    } else {
                        super::ours_status(opt.def.target)
                    };
                    // A line after a tab: plain help under the pink note, in white. (A slider acts as
                    // it moves; its pill says so.)
                    let acts = if slider.is_some() && soon { String::new() } else { super::file::when_localized(when) };
                    notes.push(format!("{acts}\t{running}"));
                }
            }
            if opt.env.is_none() && (slider.is_some() || !matches!(opt.def.target, Target::Colour(_))) {
                // What the first value, the default, is. (Of what the game shows by itself it says so.)
                let key = if slider.is_some() {
                    "look.slider.zero"
                } else if opt.def.target.layer_default().is_some() { "look.default.layer" } else { "look.default.title" };
                notes.push(format!("	{}", t(key)));
            }
            if s.manager.is_none() && opt.def.target.in_block() {
                notes.push(t("menu.status.no_hooks").to_owned());
            }
            (menu::setting_label(opt.def).to_owned(), menu::setting_about(opt.def).to_owned(), options, notes)
        }
        None => (String::new(), String::new(), Vec::new(), Vec::new()),
    };
    if tabs[tab].sections.iter().any(|s| s.title == "look.section.untested") {
        notes.push(format!("\t{}", t("menu.page_about.untested")));
    }
    let foot_note = match &s.menu.note {
        Some(note) => Some(note.clone()),
        None if pending_any => Some(t("look.pending_restart").to_owned()),
        None => None,
    };
    s.menu.look.scroll.resize(tabs.len(), 0.0);
    let compact = matches!(tabs[tab].name, COLOURS | PANELS);
    let frame = draw::Frame::of(compact);
    let mut keys = vec!['Y', 'X', 'T', 'A', 'B'];
    let layout = if let Some(b) = &mut s.menu.look.browser {
        (lines, picked) = folder_lines(b);
        (help_title, help_text, notes) = folder_help(b);
        options = Vec::new();
        keys = vec!['A', 'B'];
        let layout = ListLayout::new(frame, &lines, picked, b.scroll);
        b.scroll = layout.scroll;
        layout
    } else {
        ListLayout::new(frame, &lines, picked, s.menu.look.scroll[tab])
    };
    let badge = match lines.get(picked) {
        Some(Line::Row { badge, .. }) => *badge,
        _ => None,
    };
    if s.menu.look.browser.is_none() {
        s.menu.look.scroll[tab] = layout.scroll;
    }
    View {
        compact,
        title: t("menu.title").to_owned(),
        tabs: tabs.iter().map(|x| t(x.name).to_owned()).collect(),
        tab,
        lines,
        layout,
        picked,
        help_title,
        help_text,
        badge,
        options,
        choosing: s.menu.look.choosing,
        notes,
        foot_note,
        pad: s.menu.look.pad,
        ask_reset: s.menu.look.ask_reset,
        see: menu::see(s),
        text: text_size(s).2,
        words: Words {
            live: t("look.badge.live").to_owned(),
            restart: t("look.badge.restart").to_owned(),
            options: t("look.options").to_uppercase(),
            buttons: keys
                .into_iter()
                .map(|key| {
                    let word = match key {
                        'Y' => "look.foot.reset_all",
                        'X' => "look.foot.reset_default",
                        'T' => "look.foot.switch_tab",
                        'A' => "look.foot.select",
                        _ => "look.foot.back",
                    };
                    (t(word).to_owned(), key)
                })
                .collect(),
            reset_title: t("look.reset.title").to_owned(),
            reset_text: t("look.reset.text").to_owned(),
            yes: t("look.reset.yes").to_owned(),
            no: t("look.reset.no").to_owned(),
        },
    }
}

/// The browser's folder as the list shows it, and the line picked.
fn folder_lines(b: &browse::Browser) -> (Vec<Line>, usize) {
    use browse::Entry;
    let title = match &b.folder {
        Some(folder) => super::share::shorten_tail(&folder.to_string_lossy(), 72),
        None => t("look.browse.drives").to_owned(),
    };
    let row = |label: &str, value: String| Line::row(label, value, (None, 1), None);
    let mut lines = vec![Line::Heading(title)];
    lines.extend(b.entries.iter().map(|e| match e {
        Entry::Save => row(t("look.browse.save_as"), b.name.clone()),
        Entry::Name => row(t("look.browse.name"), if b.typing { format!("{}_", b.name) } else { String::new() }),
        Entry::Up => row("..", t("look.browse.up").to_owned()),
        Entry::Folder(name) => row(name, t("look.browse.folder").to_owned()),
        Entry::File(name) => row(Path::new(name).file_stem().map_or(name.as_str().into(), |n| n.to_string_lossy()).as_ref(), String::new()),
    }));
    (lines, b.at + 1)
}

/// What is said beside it.
fn folder_help(b: &browse::Browser) -> (String, String, Vec<String>) {
    use browse::{Entry, Purpose};
    let (title, text) = match b.purpose {
        Purpose::SaveLook => ("look.save_look.label", "look.browse.help_save"),
        Purpose::LoadLook => ("look.load_look.label", "look.browse.help_load"),
        Purpose::PickLut => ("look.lut.label", "look.lut.help_pick"),
    };
    let mut notes = Vec::new();
    if let Some(name) = &b.sure {
        notes.push(larp_core::i18n::format("look.browse.again", &[name]));
    } else if b.typing {
        notes.push(t("look.browse.typing").to_owned());
    } else if b.is_reading() {
        notes.push(format!("\t{}", t("look.browse.reading")));
    } else if let Some(e) = &b.failed {
        notes.push(larp_core::i18n::format("look.browse.failed", &[e]));
    } else if b.purpose != Purpose::SaveLook && b.folder.is_some() && !b.entries.iter().any(|e| matches!(e, Entry::File(_))) {
        notes.push(format!("\t{}", t(if b.purpose == Purpose::PickLut { "look.lut.none" } else { "look.browse.empty" })));
    }
    (t(title).to_owned(), t(text).to_owned(), notes)
}

fn opt_of<'a>(s: &'a State, key: &str) -> Option<&'a super::Opt> {
    s.opts.iter().find(|o| o.def.key == key)
}

/// The value an option has in the file (the environment's first), if any.
fn value_of(opt: &super::Opt) -> Option<f64> {
    match &opt.env {
        Some((_, v)) => Some(*v),
        None => opt.wanted.map(|i| opt.def.choices[i].value),
    }
}

/// The output size chosen (at the next start), else the console's default.
fn output_size(s: &State) -> (u32, u32) {
    match opt_of(s, "resolution").and_then(value_of) {
        Some(v) => larp_game::settings::size_of(v),
        None if crate::console::current() == crate::console::Console::SeriesS => (1920, 1080),
        None => (3840, 2160),
    }
}

/// Whether DLSS or FSR upscales (the default is the layer's DLSS or FSR).
fn upscaler_on(s: &State) -> bool {
    opt_of(s, "upscaler").and_then(value_of).is_none_or(|v| v != 0.0)
}

/// Why an option of the picture does nothing in this run, if so: its message.
fn out_of_reach(opt: &super::Opt) -> Option<&'static str> {
    match opt.def.target {
        Target::Colour(knob) if crate::picture::missing(knob) => Some("status.picture.missing"),
        Target::Colour(Knob::DepthOfField) if crate::benchflight::depth_of_field_is_off() => Some("look.dof.elsewhere"),
        _ => None,
    }
}

/// Whether the option does nothing as the others stand.
fn unused(s: &State, opt: &super::Opt) -> bool {
    match opt.def.key {
        _ if out_of_reach(opt).is_some() => true,
        "scaling_mode" => upscaler_on(s),
        "upscaler_mode" => !upscaler_on(s),
        "color_lut_strength" => s.lut.is_none(),
        _ => false,
    }
}

/// The render size of a value of the render scale or of the upscaler's mode,
/// after its name: "2/3 · 1280 × 720".
fn with_size(s: &State, opt: &super::Opt, pick: Option<usize>, text: String) -> String {
    let (w, h) = output_size(s);
    let size = match opt.def.key {
        "scaling_mode" => {
            let i = match pick {
                Some(i) => Some(i),
                None => opt.title.map(|v| v as usize),
            };
            i.and_then(|i| opt.def.choices.get(i)).and_then(|c| {
                let (a, b) = c.text.split_once('/')?;
                let (a, b): (f64, f64) = (a.parse().ok()?, b.parse().ok()?);
                Some(((w as f64 * a / b).round() as u32, (h as f64 * a / b).round() as u32))
            })
        }
        "upscaler_mode" => {
            let r = match &opt.env {
                Some((_, v)) => *v,
                None => pick.map_or(0.5, |i| opt.def.choices[i].value),
            };
            let side = |x: u32| (((x as f64 * r) / 16.0).round() as u32 * 16).max(16);
            Some((side(w), side(h)))
        }
        _ => None,
    };
    match size {
        Some((a, b)) => format!("{text} · {a} × {b}"),
        None => text,
    }
}

/// Shows the menu as it stands in the new look, once it is painted. False if
/// it cannot be (the caller shows the classic panel).
pub(super) fn show(s: &mut State) -> bool {
    if s.opts.is_empty() {
        return false;
    }
    painter::show(view(s))
}

/// The new look is shown no more: the menu closed, or took the classic panel.
pub(super) fn gone() {
    painter::gone();
}

/// Whether the new look cannot be painted any more in this run: the classic panel takes the keys.
pub(super) fn broken() -> bool {
    painter::broken()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn untested_tabs() {
        assert_eq!(untested_tab("shadow_soft_shadows"), 1);
        assert_eq!(untested_tab("rt_local_shadows"), 1);
        assert_eq!(untested_tab("water_quality"), 3);
        assert_eq!(untested_tab("texture_distance_hd_models"), 2);
        assert_eq!(untested_tab("object_detail_distance"), 2);
        assert_eq!(untested_tab("lighting_quality"), 0);
    }

    #[test]
    fn controls_tab_includes_keyboard_driving_toggle() {
        let controls = LAYOUT
            .iter()
            .find(|(tab, _)| *tab == "look.tab.controls")
            .expect("controls tab");
        assert!(
            controls
                .1
                .iter()
                .any(|(_, items)| items.contains(&"*keyboard_driving"))
        );
    }

    /// Every option there is, none of them set: the menu as a new player has it.
    fn fresh() -> State {
        use crate::settings::{Opt, SETTINGS, file};
        State {
            path: Default::default(),
            file: file::File::parse(""),
            opts: SETTINGS
                .iter()
                .map(|def| Opt { def, wanted: None, running: None, queued: None, title: None, env: None })
                .collect(),
            lut: None,
            menu: Default::default(),
            manager: None,
            live: false,
            applied: false,
        }
    }

    #[test]
    fn moving_up_from_the_bottom_moves_the_highlight_inside_the_list() {
        let mut state = fresh();
        let bottom = draw::Frame::of(false).lines().1;
        // Up on the first Display option wraps to the last one.
        act_on(&mut state, UP);
        let last = view(&mut state);
        assert_eq!(last.layout.bounds[last.picked].1 - last.layout.scroll, bottom);
        act_on(&mut state, UP);
        let up = view(&mut state);
        assert!(up.picked < last.picked);
        assert_eq!(up.layout.scroll, last.layout.scroll);
        assert!(up.layout.bounds[up.picked].1 - up.layout.scroll < bottom);

        act_on(&mut state, NEXT_PAGE);
        assert_eq!(view(&mut state).layout.scroll, 0.0);
        act_on(&mut state, PREV_PAGE);
        let back = view(&mut state);
        assert_eq!((back.picked, back.layout.scroll), (up.picked, up.layout.scroll));
    }

    #[test]
    fn scrolling_up_keeps_the_heading_with_its_first_row() {
        let frame = draw::Frame::of(false);
        let mut lines = vec![Line::row("option", "value".into(), (Some(0), 2), None); 24];
        lines[9] = Line::Heading("section".into());
        let bottom = ListLayout::new(frame, &lines, 23, 0.0);
        let up = ListLayout::new(frame, &lines, 10, bottom.scroll);
        assert_eq!(up.bounds[9].0 - up.scroll, frame.lines().0);
        let short = ListLayout::new(frame, &lines[..3], 2, up.scroll);
        assert_eq!(short.scroll, 0.0);
    }

    #[test]
    fn every_tab_is_painted_at_every_text_size() {
        let mut state = fresh();
        for tab in 0..tabs(&state).len() {
            state.menu.look.tab = tab;
            for (_, _, text) in TEXTS {
                for (pad, ask_reset, choosing) in [(false, false, None), (true, true, None), (false, false, Some(0))] {
                    let shown = View { text, pad, ask_reset, choosing, ..view(&mut state) };
                    let picture = draw::paint(&shown, 640, 360).expect("painted");
                    assert!(picture.canvas.px.chunks_exact(4).any(|p| p[3] == 255), "tab {tab}: text on it");
                }
            }
        }
        assert!(draw::paint(&view(&mut state), 40, 20).is_none(), "too small");
    }

    /// In every language, at every size of the letters: no row's explanation loses its end, no
    /// text runs into another, and all of it is on the menu's glass.
    #[test]
    fn nothing_is_cut_and_no_text_is_on_another() {
        let _guard = crate::settings::test_globals();
        let before = larp_core::i18n::language();
        let mut wrong = std::collections::BTreeSet::new();
        for (language, _) in larp_core::i18n::languages() {
            larp_core::i18n::set_language(Some(language));
            let mut state = fresh();
            state.live = true;
            for tab in 0..tabs(&state).len() {
                state.menu.look.tab = tab;
                state.menu.look.row = vec![0; 16];
                let mut shown = view(&mut state);
                for (_, _, text) in TEXTS {
                    for (pad, note) in [(false, None), (true, Some(t("look.pending_restart").to_owned()))] {
                        (shown.text, shown.pad, shown.foot_note) = (text, pad, note);
                        let (texts, _) = draw::tests::laid_out(&shown, false);
                        for (i, a) in texts.iter().enumerate() {
                            for b in &texts[i + 1..] {
                                let wide = a.at[2].min(b.at[2]) - a.at[0].max(b.at[0]);
                                let high = a.at[3].min(b.at[3]) - a.at[1].max(b.at[1]);
                                if wide > 1.0 && high > 1.0 {
                                    wrong.insert(format!("{language} tab {tab} at {text}: {:?} on {:?}, {wide:.0} x {high:.0}", a.text, b.text));
                                }
                            }
                            if a.at[0] < 32.0 || a.at[2] > 1888.0 || a.at[1] < 20.0 || a.at[3] > 1076.0 {
                                wrong.insert(format!("{language} tab {tab} at {text}: {:?} leaves the glass", a.text));
                            }
                        }
                    }
                }
                // Every other row's explanation, in the largest letters.
                let rows = shown.lines.iter().filter(|l| matches!(l, Line::Row { .. })).count();
                for row in 0..rows {
                    state.menu.look.row = vec![row; 16];
                    let shown = View { text: TEXTS.map(|t| t.2).into_iter().fold(1.0, f32::max), ..view(&mut state) };
                    for cut in draw::tests::laid_out(&shown, true).1 {
                        wrong.insert(format!("{language} tab {tab}: the explanation of {cut} is cut"));
                    }
                }
            }
        }
        larp_core::i18n::set_language(Some(before));
        assert!(wrong.is_empty(), "{} places:\n{}", wrong.len(), wrong.into_iter().take(60).collect::<Vec<_>>().join("\n"));
    }

    /// The whole picture is the menu's ground, as see-through as chosen; a menu at the side
    /// leaves the rest of the picture alone.
    #[test]
    fn the_ground_is_as_see_through_as_chosen() {
        let mut state = fresh();
        for see in menu::SEES {
            let shown = View { see, ..view(&mut state) };
            let picture = draw::paint(&shown, 1920, 1080).expect("painted");
            assert_eq!((picture.canvas.w, picture.canvas.h, picture.at), (1920, 1080, (0, 0)));
            let corner = picture.canvas.px[3];
            assert_eq!(corner, (255.0 * (1.0 - f32::from(see) / 100.0)).round() as u8, "{see} %");
        }
        let mut side = view(&mut state);
        side.compact = true;
        side.layout = ListLayout::new(draw::Frame::of(true), &side.lines, side.picked, 0.0);
        let picture = draw::paint(&side, 1920, 1080).expect("painted");
        assert!(picture.canvas.w < 1920 / 2 && picture.at.0 > 0, "a panel at the left");
    }

    /// The start options whose pill says they act at once are the ones that do, and an option
    /// of the title says what its setting says.
    #[test]
    fn pills_say_when_a_change_acts() {
        let mut state = fresh();
        state.live = true;
        for tab in 0..tabs(&state).len() {
            state.menu.look.tab = tab;
            let items = rows(&tabs(&state)[tab]);
            let shown = view(&mut state);
            let pills = shown.lines.iter().filter_map(|l| match l {
                Line::Row { badge, .. } => Some(*badge),
                Line::Heading(_) => None,
            });
            for (item, pill) in items.iter().zip(pills) {
                match *item {
                    Item::Opt(o) => assert_eq!(pill, Some(Badge::of(state.opts[o].when(true)))),
                    Item::Console | Item::Heap => assert_eq!(pill, Some(Badge::Restart)),
                    Item::Export | Item::Import | Item::SaveLook | Item::LoadLook | Item::Restart | Item::Quit => {
                        assert_eq!(pill, None);
                    }
                    Item::Start(i) if super::super::extra::STARTS[i].key == "perf_overlay" => {
                        assert_eq!(pill, Some(Badge::Restart), "the panel a start begins with");
                    }
                    Item::Start(_) => assert!(pill.is_some()),
                    _ => assert_eq!(pill, Some(Badge::Live)),
                }
            }
        }
    }

    /// A menu of its own folder, with the cursor on the option `key` in the tab of the colours.
    fn colour_tab(name: &str, key: &str) -> (State, std::path::PathBuf, usize) {
        let dir = std::env::temp_dir().join(format!("legend-look-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let mut state = State { path: dir.join("settings.ini"), ..fresh() };
        let o = state.opts.iter().position(|o| o.def.key == key).unwrap();
        let tabs = tabs(&state);
        state.menu.look.tab = tabs.iter().position(|t| t.name == COLOURS).unwrap();
        state.menu.look.row = vec![0; tabs.len()];
        state.menu.look.row[state.menu.look.tab] = rows(&tabs[state.menu.look.tab]).iter().position(|i| *i == Item::Opt(o)).unwrap();
        (state, dir, o)
    }

    fn picked(shown: &View) -> (String, Control) {
        match &shown.lines[shown.picked] {
            Line::Row { value, control, .. } => (value.clone(), *control),
            Line::Heading(_) => panic!("a heading is picked"),
        }
    }

    /// Every slider of the menu is at 0 at first, the game's own, and 0 is in the middle unless
    /// there is nothing on one side of it.
    #[test]
    fn zero_is_the_games_own_on_every_slider() {
        let state = fresh();
        let mut found = 0;
        for opt in &state.opts {
            let Some(zero) = zero(opt) else {
                let a_switch = opt.def.choices.len() == 1;
                assert!(!matches!(opt.def.target, Target::Colour(_)) || a_switch, "{}", opt.def.key);
                continue;
            };
            found += 1;
            assert_eq!((shown(opt, zero).as_str(), at(opt, zero)), ("0", zero), "{}", opt.def.key);
            let last = opt.def.choices.len() - 1;
            assert!(zero == 0 || zero == last || zero * 2 == last, "{}: {zero} of {last}", opt.def.key);
        }
        assert_eq!(found, 15, "twelve of the picture, gamma, exposure, sharpening");
        // The game's own gamma is not always 15: where it is, is 0.
        let mut gamma = fresh().opts.into_iter().find(|o| o.def.key == "gamma").unwrap();
        gamma.title = Some(17.0);
        assert_eq!(zero(&gamma), Some(17));
        gamma.wanted = Some(15);
        assert_eq!(shown(&gamma, 17), "-2");
    }

    #[test]
    fn a_slider_moves_faster_when_held_and_stops_at_zero_and_at_its_ends() {
        let (mut s, dir, o) = colour_tab("slider", "color_saturation");
        let value = |s: &State| s.opts[o].wanted.map_or(0, |i| s.opts[o].def.choices[i].value as i32);
        assert_eq!(picked(&view(&mut s)), ("0".into(), Control::Slider { at: 0.5, zero: 0.5 }));
        act_on(&mut s, RIGHT);
        assert_eq!(value(&s), 1);
        assert_eq!(picked(&view(&mut s)).0, "+1");
        assert!(!s.path.exists(), "written when it rests");
        // Held.
        for run in 1..200 {
            s.menu.look.run = run;
            act_on(&mut s, LEFT);
            if run == 1 {
                assert_eq!((value(&s), s.opts[o].wanted), (0, None), "the game's own again");
            }
        }
        assert_eq!(value(&s), -100);
        assert_eq!(picked(&view(&mut s)), ("-100".into(), Control::Slider { at: 0.0, zero: 0.5 }));
        // From -100 in steps of 5 and then across 0 it stops there.
        let mut passed = Vec::new();
        for _ in 0..60 {
            act_on(&mut s, RIGHT);
            passed.push(value(&s));
        }
        assert!(passed.contains(&0) && passed.ends_with(&[100, 100]), "{passed:?}");
        menu::settle(&mut s);
        assert!(std::fs::read_to_string(&s.path).unwrap().contains("color_saturation = 100"));
        // Enter does nothing on it, X goes back to the game's own.
        act_on(&mut s, CONFIRM);
        assert_eq!((value(&s), s.menu.look.choosing), (100, None));
        act_on(&mut s, RESET);
        assert_eq!(s.opts[o].wanted, None);
        assert!(on_long_slider(&s));
        menu::close(&mut s);
        assert!(std::fs::read_to_string(&s.path).unwrap().contains("color_saturation = default"));
        std::fs::remove_dir_all(dir).unwrap();
    }

    /// What the whole tab shows is set back by one question, sharpening and gamma with it.
    #[test]
    fn the_tab_goes_back_to_the_games_own_at_once() {
        let (mut s, dir, _) = colour_tab("reset", "color_tint");
        for o in colours(&s) {
            s.opts[o].wanted = Some(0);
        }
        assert_eq!(colours(&s).len(), larp_game::settings::Knob::COUNT + 2);
        act_on(&mut s, RESET_ALL);
        assert!(view(&mut s).ask_reset);
        act_on(&mut s, CONFIRM);
        assert!(s.opts.iter().all(|o| o.wanted.is_none()));
        assert!(s.path.exists());
        std::fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn a_look_is_saved_and_loaded() {
        let (mut s, dir, o) = colour_tab("looks", "fx_bloom");
        let sharp = s.opts.iter().position(|o| o.def.key == "upscaler_sharpening").unwrap();
        let grain = s.opts.iter().position(|o| o.def.key == "fx_film_grain").unwrap();
        s.opts[o].wanted = Some(30);
        s.opts[sharp].wanted = Some(4);
        s.opts[grain].wanted = Some(0);
        let file = dir.join("looks").join("Night.ini");
        save_look(&s, &file).unwrap();
        let text = std::fs::read_to_string(&file).unwrap();
        assert!(text.contains("fx_bloom = -70") && text.contains("upscaler_sharpening = 0.4"), "{text}");
        assert!(!text.contains("resolution") && !text.contains("C:"), "only the picture's: {text}");
        // Another picture, then the look again: what it does not name is the game's own.
        let tint = s.opts.iter().position(|o| o.def.key == "color_tint").unwrap();
        s.opts[o].wanted = Some(150);
        s.opts[tint].wanted = Some(3);
        std::fs::write(&file, text.replace("color_tint = default\n", "")).unwrap();
        load_look(&mut s, &file).unwrap();
        assert_eq!([o, sharp, grain, tint].map(|o| s.opts[o].wanted), [Some(30), Some(4), Some(0), None]);
        // It is a settings file: the menu's import takes it as well.
        let plan = super::super::share::plan(&super::super::share::parse(&text).unwrap());
        assert!(plan.skipped.is_empty() && plan.ignored.is_empty());
        assert_eq!(plan.count(), colours(&s).len() + 1, "and which .cube look, or that there is none");
        // No look is taken from another kind of file, nor another program's file written over.
        let other = dir.join("desktop.ini");
        for text in ["[.ShellClassInfo]\nIcon=1\n", "[legend-settings]\nversion = 1\n[settings]\nresolution = default\n"] {
            std::fs::write(&other, text).unwrap();
            assert!(load_look(&mut s, &other).is_err());
            assert_eq!(s.opts[o].wanted, Some(30), "nothing changed");
        }
        std::fs::write(&other, "[.ShellClassInfo]\nIcon=1\n").unwrap();
        assert!(save_look(&s, &other).is_err());
        assert!(std::fs::read_to_string(&other).unwrap().starts_with("[.Shell"));
        std::fs::remove_dir_all(dir).unwrap();
    }

    /// Straight to a look's file and back, as the threads do it.
    fn save_look(s: &State, file: &Path) -> Result<(), String> {
        write_look(file, &look_text(s), true).map(|done| assert_eq!(done, browse::Done::Saved))
    }

    fn load_look(s: &mut State, file: &Path) -> Result<(), String> {
        let browse::Done::Read(lines) = read_look(file)? else { panic!("read") };
        take_look(s, &lines)
    }

    /// The comparison takes nothing away: every value is the one set once it ends, and it ends
    /// when the menu closes or a value changes.
    #[test]
    fn the_comparison_keeps_what_is_set() {
        let (mut s, dir, o) = colour_tab("compare", "gamma");
        s.live = true;
        s.opts[o].wanted = Some(20);
        compare(&mut s, true);
        assert!(s.menu.look.comparing);
        assert_eq!((s.opts[o].wanted, s.opts[o].queued), (Some(20), Some(None)));
        assert_eq!(picked(&view(&mut s)).0, "+5");
        compare(&mut s, false);
        assert_eq!(s.opts[o].queued, Some(Some(20)));
        compare(&mut s, true);
        act_on(&mut s, RIGHT);
        assert!(!s.menu.look.comparing);
        assert_eq!((s.opts[o].wanted, s.opts[o].queued), (Some(21), Some(Some(21))));
        compare(&mut s, true);
        menu::close(&mut s);
        assert!(!s.menu.look.comparing);
        std::fs::remove_dir_all(dir).unwrap();
    }

    /// Through the rows and keys: a look saved in the browser and loaded from it.
    #[test]
    fn the_browser_saves_and_loads_from_the_tab() {
        let (mut s, dir, o) = colour_tab("browser", "color_contrast");
        let tab = s.menu.look.tab;
        s.opts[o].wanted = Some(80);
        let row = |s: &State, item: Item| rows(&tabs(s)[tab]).iter().position(|i| *i == item).unwrap();
        let wait = |s: &mut State| {
            let began = std::time::Instant::now();
            while s.menu.look.browser.as_ref().is_some_and(browse::Browser::is_reading) || s.menu.look.work.is_some() {
                news(s);
                assert!(began.elapsed().as_secs() < 10);
                std::thread::sleep(std::time::Duration::from_millis(2));
            }
        };
        s.menu.look.row[tab] = row(&s, Item::SaveLook);
        act_on(&mut s, CONFIRM);
        // (Shown while the folder is still being read.)
        assert!(draw::paint(&view(&mut s), 640, 360).is_some());
        wait(&mut s);
        let shown = view(&mut s);
        assert_eq!(picked(&shown).0, "Look 1");
        assert_eq!(shown.words.buttons.len(), 2);
        act_on(&mut s, CONFIRM);
        wait(&mut s);
        let file = dir.join("looks").join("Look 1.ini");
        assert!(s.menu.look.browser.is_none() && file.is_file());
        assert!(s.menu.note.is_some());
        // Over one that is there only after asking, also before its folder is read.
        let kept = std::fs::read(&file).unwrap();
        s.opts[o].wanted = Some(90);
        browse(&mut s, browse::Purpose::SaveLook);
        s.menu.look.browser.as_mut().unwrap().name = "Look 1".to_owned();
        act_on(&mut s, CONFIRM);
        wait(&mut s);
        assert_eq!((s.menu.look.browser.as_ref().unwrap().sure.as_deref(), std::fs::read(&file).unwrap() == kept), (Some("Look 1.ini"), true));
        act_on(&mut s, CONFIRM);
        wait(&mut s);
        assert!(s.menu.look.browser.is_none() && std::fs::read(&file).unwrap() != kept);
        // One the list does not have (hidden, or past its end) is asked about once as well.
        let kept = std::fs::read(&file).unwrap();
        s.opts[o].wanted = Some(95);
        browse(&mut s, browse::Purpose::SaveLook);
        wait(&mut s);
        let b = s.menu.look.browser.as_mut().unwrap();
        b.name = "Look 1".to_owned();
        b.entries.retain(|e| !matches!(e, browse::Entry::File(_)));
        act_on(&mut s, CONFIRM);
        wait(&mut s);
        assert_eq!((s.menu.look.browser.as_ref().unwrap().sure.as_deref(), std::fs::read(&file).unwrap() == kept), (Some("Look 1.ini"), true));
        act_on(&mut s, CONFIRM);
        wait(&mut s);
        assert!(s.menu.look.browser.is_none() && std::fs::read(&file).unwrap() != kept);
        s.opts[o].wanted = None;
        compare(&mut s, true);
        s.menu.look.row[tab] = row(&s, Item::LoadLook);
        act_on(&mut s, CONFIRM);
        wait(&mut s);
        assert_eq!(view(&mut s).picked, 2, "on the look, under the way up");
        act_on(&mut s, CONFIRM);
        wait(&mut s);
        assert_eq!((s.opts[o].wanted, s.menu.look.browser.is_none()), (Some(95), true));
        assert!(!s.menu.look.comparing, "what is loaded is seen");
        // Back leaves it, and the tab is as it was.
        act_on(&mut s, CONFIRM);
        act_on(&mut s, BACK);
        assert!(s.menu.look.browser.is_none());
        assert_eq!(s.menu.look.row[tab], row(&s, Item::LoadLook));
        std::fs::remove_dir_all(dir).unwrap();
    }

    /// The looks from `.cube` files: gone through, taken from the list and from a folder elsewhere,
    /// kept, saved, exported, and gone with everything else.
    #[test]
    fn a_lut_is_picked_and_kept() {
        let _held = super::super::test_globals();
        crate::cube::these_are_listed(&["04-Forest-45", "05-Desert-40", "my; own #1"]);
        let (mut s, dir, strength) = colour_tab("lut", "color_lut_strength");
        let tab = s.menu.look.tab;
        assert_eq!(rows(&tabs(&s)[tab])[0], Item::Lut, "at the top");
        s.menu.look.row[tab] = 0;
        let now = |s: &mut State| {
            let shown = view(s);
            let Line::Row { value, control: Control::Slider { zero: 0.0, .. }, dim, .. } = &shown.lines[shown.picked + 1] else { panic!("the strength") };
            (picked(&shown).0, value.clone(), *dim)
        };
        let is = |name: &str, strength: &str, dim: bool| (name.to_owned(), strength.to_owned(), dim);
        assert_eq!(now(&mut s), is(t("menu.choice.off"), "0", true));
        // One is taken at full strength; its strength then stays from one to the next.
        act_on(&mut s, RIGHT);
        assert_eq!(now(&mut s), is("Forest", "100", false));
        s.opts[strength].wanted = Some(40);
        act_on(&mut s, RIGHT);
        assert_eq!(now(&mut s), is("Desert", "40", false));
        act_on(&mut s, RIGHT);
        menu::settle(&mut s);
        let kept = || super::super::layer_value_in(&std::fs::read_to_string(dir.join("settings.ini")).unwrap(), "color_lut");
        assert_eq!(kept().as_deref(), Some("my; own #1"));
        // Round the end is none, which is 0, the game's own.
        act_on(&mut s, RIGHT);
        assert_eq!(now(&mut s), is(t("menu.choice.off"), "0", true));
        assert_eq!((s.lut.as_deref(), s.opts[strength].wanted), (None, None));
        act_on(&mut s, LEFT);
        assert_eq!(now(&mut s), is("my; own #1", "100", false));
        // Its name goes into a look and into the export, whatever is in it.
        let file = dir.join("looks").join("Film.ini");
        save_look(&s, &file).unwrap();
        act_on(&mut s, RESET);
        assert_eq!(now(&mut s), is(t("menu.choice.off"), "0", true));
        load_look(&mut s, &file).unwrap();
        assert_eq!(now(&mut s), is("my; own #1", "100", false));
        let exported = |s: &State| super::super::share::plan(&super::super::share::parse(&super::super::share::render(&super::super::share::snapshot(s))).unwrap());
        assert_eq!(exported(&s).lut, Some(Some("my; own #1".to_owned())));
        // Enter lists them, the last line is the way to the folders.
        act_on(&mut s, CONFIRM);
        assert_eq!((s.menu.look.choosing, view(&mut s).options.len()), (Some(3), 5));
        act_on(&mut s, UP);
        act_on(&mut s, CONFIRM);
        assert_eq!(now(&mut s).0, "Desert");
        act_on(&mut s, CONFIRM);
        act_on(&mut s, DOWN);
        act_on(&mut s, DOWN);
        act_on(&mut s, CONFIRM);
        let b = s.menu.look.browser.as_mut().expect("the folders");
        assert_eq!((b.purpose, b.folder.as_deref().and_then(Path::file_name)), (browse::Purpose::PickLut, Some("luts".as_ref())));
        // One from elsewhere is kept by its path, stays in the row and in a look, not in an export.
        std::fs::create_dir_all(dir.join("more")).unwrap();
        let elsewhere = dir.join("more").join("Night Drive.cube");
        std::fs::write(&elsewhere, "LUT_3D_SIZE 2\n").unwrap();
        s.menu.look.browser = Some(browse::Browser::open(browse::Purpose::PickLut, dir.join("more")));
        let began = std::time::Instant::now();
        while s.menu.look.browser.as_ref().unwrap().is_reading() {
            assert!(began.elapsed().as_secs() < 10);
            news(&mut s);
        }
        act_on(&mut s, CONFIRM);
        assert!(s.menu.look.browser.is_none() && s.menu.note.is_some());
        assert_eq!(s.lut.as_deref(), elsewhere.to_str());
        assert_eq!(view(&mut s).options.len(), 6);
        save_look(&s, &file).unwrap();
        assert_eq!(exported(&s).lut, None);
        // (Its eight entries are missing: that is said, and the picture is the game's.)
        let began = std::time::Instant::now();
        while crate::cube::failed().is_none() {
            assert!(began.elapsed().as_secs() < 10);
        }
        assert!(view(&mut s).notes[0].contains("0 entries of 8"));
        assert!(!larp_gpu::lut::wanted());
        // The whole tab back to the game's own, then the look again, then a look without one.
        act_on(&mut s, RESET_ALL);
        act_on(&mut s, CONFIRM);
        assert_eq!(now(&mut s), is(t("menu.choice.off"), "0", true));
        assert_eq!(kept().as_deref(), Some("default"));
        load_look(&mut s, &file).unwrap();
        assert_eq!(s.lut.as_deref(), elsewhere.to_str());
        // (One written by hand, without a strength, is laid on whole.)
        let text = std::fs::read_to_string(&file).unwrap();
        let of_strength = |text: &str| text.lines().filter(|l| !l.starts_with("color_lut_strength")).map(|l| format!("{l}\n")).collect::<String>();
        s.opts[strength].wanted = Some(10);
        std::fs::write(&file, of_strength(&text)).unwrap();
        load_look(&mut s, &file).unwrap();
        assert_eq!(s.opts[strength].wanted, s.opts[strength].def.choices.len().checked_sub(1));
        std::fs::write(&file, &text).unwrap();
        let without: String = text.lines().filter(|l| !l.starts_with("color_lut =")).map(|l| format!("{l}\n")).collect();
        std::fs::write(&file, without.replace("default", "0")).unwrap();
        load_look(&mut s, &file).unwrap();
        assert_eq!(s.lut, None);
        // Nothing of a file of someone else's reaches for a network.
        std::fs::write(&file, "[legend-settings]\nversion = 1\n[settings]\ncolor_tint = 3\ncolor_lut = \\\\server\\x\\y.cube\n").unwrap();
        load_look(&mut s, &file).unwrap();
        assert_eq!(s.lut, None);
        std::fs::remove_dir_all(dir).unwrap();
    }

    /// While a look's name is written, its letters are no commands: M does not change the
    /// style, F resets nothing, Q and E turn no tab, and the title gets none of them.
    #[test]
    fn letters_of_a_name_are_no_commands() {
        use super::super::{input_with_state, state};
        let _held = super::super::test_globals();
        let (mut s, dir, _) = colour_tab("typing", "color_tint");
        let tab = s.menu.look.tab;
        s.menu.look.row[tab] = rows(&tabs(&s)[tab]).iter().position(|i| *i == Item::SaveLook).unwrap();
        *state() = Some(s);
        let press = |action: u32, vk: u8| {
            assert!(input_with_state(action, 0, &[vk]), "the title gets nothing");
            assert!(input_with_state(0, 0, &[]));
        };
        press(menu::TOGGLE, 0x79);
        press(CONFIRM, 0x0D);
        let began = std::time::Instant::now();
        while state().as_ref().unwrap().menu.look.browser.as_ref().unwrap().is_reading() {
            assert!(began.elapsed().as_secs() < 10);
            assert!(input_with_state(0, 0, &[]));
        }
        press(DOWN, 0x28);
        press(CONFIRM, 0x0D);
        for _ in 0.."Look 1".len() {
            press(0, 0x08);
        }
        for (action, letter) in [(menu::STYLE, b'M'), (RESET_ALL, b'F'), (PREV_PAGE, b'Q'), (NEXT_PAGE, b'E'), (RESET, b' ')] {
            press(action, letter);
        }
        press(0, b'7');
        press(CONFIRM, 0x0D);
        {
            let guard = state();
            let s = guard.as_ref().unwrap();
            let b = s.menu.look.browser.as_ref().unwrap();
            assert_eq!((b.name.as_str(), b.typing), ("mfqe 7", false));
            assert!(!menu::classic(s) && s.menu.look.tab == tab && !s.menu.look.ask_reset);
        }
        // A pad ends the writing with any of its buttons, and stays in the browser.
        {
            let mut guard = state();
            let s = guard.as_mut().unwrap();
            s.menu.look.browser.as_mut().unwrap().typing = true;
            assert!(type_into(s, &[], true));
            let b = s.menu.look.browser.as_ref().unwrap();
            assert_eq!((b.name.as_str(), b.typing), ("mfqe 7", false));
        }
        // The next Enter saves it under that name.
        press(CONFIRM, 0x0D);
        let began = std::time::Instant::now();
        while state().as_ref().unwrap().menu.look.work.is_some() {
            assert!(began.elapsed().as_secs() < 10);
            assert!(input_with_state(0, 0, &[]));
        }
        assert!(dir.join("looks").join("mfqe 7.ini").is_file());
        input_with_state(menu::TOGGLE, 0, &[0x79]);
        *state() = None;
        std::fs::remove_dir_all(dir).unwrap();
    }

    /// Pictures of the menu for the eye, as `name-width-height-left-top.rgba` (straight alpha) in
    /// `LARP_MENU_PICTURES`.
    #[test]
    #[ignore = "writes pictures; run with LARP_MENU_PICTURES"]
    fn pictures() {
        let Some(into) = std::env::var_os("LARP_MENU_PICTURES") else { return };
        let into = std::path::PathBuf::from(into);
        larp_core::i18n::initialize(None);
        let mut state = fresh();
        state.live = true;
        let write = |name: &str, shown: &View| {
            for (w, h) in [(1920u32, 1080u32), (2560, 1440)] {
                let began = std::time::Instant::now();
                let picture = draw::paint(shown, w, h).expect("painted");
                let pixels = picture.canvas.pixels();
                println!("{name} {w}x{h}: {:.1} ms", began.elapsed().as_secs_f64() * 1e3);
                let name = format!("{name}-{w}x{h}-{}-{}-{}-{}.rgba", picture.canvas.w, picture.canvas.h, picture.at.0, picture.at.1);
                std::fs::write(into.join(name), pixels.as_flattened()).expect("written");
            }
        };
        let names = ["anzeige", "steuerung", "hud", "speicher", "hochskalierung", "farbe", "bilder"];
        for (tab, name) in names.iter().enumerate() {
            state.menu.look.tab = tab;
            state.menu.look.row = vec![3; 12];
            write(name, &view(&mut state));
        }
        // The colours as someone has set them, its sliders further down, and the looks.
        let own = std::env::temp_dir().join(format!("legend-pictures-{}", std::process::id()));
        std::fs::create_dir_all(own.join("looks")).expect("a folder");
        for look in ["Beach day", "Neon nights", "Noir"] {
            std::fs::write(own.join("looks").join(format!("{look}.ini")), "").expect("written");
        }
        state.path = own.join("settings.ini");
        state.menu.look.tab = 5;
        for (key, at) in [("color_exposure", 115), ("gamma", 13), ("color_contrast", 62), ("color_shadows", 70), ("color_highlights", 135), ("color_saturation", 118), ("color_temperature", 122), ("fx_bloom", 55), ("upscaler_sharpening", 3), ("fx_film_grain", 0)] {
            state.opts.iter_mut().find(|o| o.def.key == key).expect("an option").wanted = Some(at);
        }
        for (name, row) in [("farbe-eigen", 8), ("farbe-unten", 20)] {
            state.menu.look.row = vec![row; 12];
            write(name, &view(&mut state));
        }
        let mut shown = view(&mut state);
        shown.pad = true;
        write("farbe-pad", &shown);
        for (name, purpose) in [("look-speichern", browse::Purpose::SaveLook), ("look-laden", browse::Purpose::LoadLook)] {
            browse(&mut state, purpose);
            while !news(&mut state) {
                std::thread::yield_now();
            }
            write(name, &view(&mut state));
        }
        state.menu.look.browser = None;
        crate::cube::these_are_listed(&crate::cube::OURS.map(|o| o.0));
        state.lut = Some(crate::cube::OURS[1].0.to_owned());
        state.opts.iter_mut().find(|o| o.def.key == "color_lut_strength").expect("an option").wanted = Some(100);
        state.menu.look.row = vec![0; 12];
        let mut shown = view(&mut state);
        shown.notes = vec!["\tD:\\Legend-FAC\\luts".to_owned()];
        write("lut", &shown);
        shown.pad = true;
        write("lut-pad", &shown);
        shown.choosing = Some(2);
        write("lut-auswahl", &shown);
        state.menu.look.browser = Some(browse::Browser::open(browse::Purpose::PickLut, Path::new(env!("CARGO_MANIFEST_DIR")).ancestors().nth(2).expect("the tree").join("luts")));
        while !news(&mut state) {
            std::thread::yield_now();
        }
        write("lut-ordner", &view(&mut state));
        state.menu.look.browser = None;
        std::fs::remove_dir_all(own).expect("removed");
        state.menu.look.tab = 0;
        let mut shown = view(&mut state);
        shown.pad = true;
        write("anzeige-pad", &shown);
        shown.text = 1.4;
        shown.foot_note = Some(t("look.pending_restart").to_owned());
        write("anzeige-gross", &shown);
        shown.text = 1.0;
        shown.choosing = Some(1);
        write("anzeige-auswahl", &shown);
        shown.ask_reset = true;
        write("anzeige-frage", &shown);
        state.menu.look.tab = tabs(&state).iter().position(|t| t.name == UNTESTED_TABS[1]).unwrap();
        write("ungetestet", &view(&mut state));
    }
}
