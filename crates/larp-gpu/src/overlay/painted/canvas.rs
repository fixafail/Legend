// Ported from the author's own panel (crates/darner-gpu/src/host/blend.rs, their Darner branch);
// reworked for Legend[FAC]: slim Segoe UI faces, letters set on a baseline, one soft shadow in
// place of the dark halo around every letter.
//! The text of the painted panels: Windows' own fonts (GDI, smoothed) drawn into a premultiplied
//! RGBA picture on the processor, which the overlay blends over the swap chain's buffer.

use std::cell::RefCell;

/// A premultiplied RGBA picture (bytes R, G, B, A).
#[derive(Clone)]
pub struct Canvas {
    pub w: u32,
    pub h: u32,
    pub px: Vec<u8>,
    /// Every text drawn, with the left, top, right and bottom of its letters.
    #[cfg(test)]
    pub texts: Vec<(String, [f32; 4])>,
}

/// A text's face: Segoe UI in three weights (the plain one where Windows has not got the others).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum Face {
    #[default]
    Regular,
    /// The large figures.
    Light,
    /// Small headings.
    Strong,
}

/// The letters a text is in: Segoe UI has no Chinese ones.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
enum Script {
    #[default]
    Latin,
    Simplified,
    Traditional,
}

impl Script {
    /// The one of the language shown.
    fn shown() -> Script {
        match larp_core::i18n::language() {
            "zh-CN" => Script::Simplified,
            "zh-TW" => Script::Traditional,
            _ => Script::Latin,
        }
    }
}

impl Face {
    /// The name Windows knows it by, and gives back.
    fn name(self, script: Script) -> &'static str {
        match (script, self) {
            (Script::Latin, Face::Regular) => "Segoe UI",
            (Script::Latin, Face::Light) => "Segoe UI Semilight",
            (Script::Latin, Face::Strong) => "Segoe UI Semibold",
            (Script::Simplified, Face::Light) => "Microsoft YaHei UI Light",
            (Script::Simplified, _) => "Microsoft YaHei UI",
            (Script::Traditional, Face::Light) => "Microsoft JhengHei UI Light",
            (Script::Traditional, _) => "Microsoft JhengHei UI",
        }
    }

    /// How heavy it is asked for: Segoe UI has the weight in the name.
    fn weight(self, script: Script) -> i32 {
        if script != Script::Latin && self == Face::Strong { 700 } else { 400 }
    }
}

/// Horizontal placement of a text at its `x`.
#[derive(Clone, Copy, PartialEq)]
pub enum Align {
    Left,
    Right,
}

/// A text's coverage: its size, the row its baseline is the lower edge of, how far it reaches to
/// the right (both without the pixel kept clear at its left), and a byte a pixel.
struct Mask {
    w: u32,
    h: u32,
    base: i32,
    advance: f32,
    cover: Vec<u8>,
}

impl Canvas {
    pub fn new(w: u32, h: u32) -> Canvas {
        Canvas {
            w,
            h,
            px: vec![0; (w * h * 4) as usize],
            #[cfg(test)]
            texts: Vec::new(),
        }
    }

    /// The whole picture in one colour.
    pub fn clear(&mut self, [r, g, b]: [u8; 3], alpha: f32) {
        let a = alpha.clamp(0.0, 1.0);
        let by = |c: u8| (f32::from(c) * a).round() as u8;
        let pixel = [by(r), by(g), by(b), (255.0 * a).round() as u8];
        for p in self.px.chunks_exact_mut(4) {
            p.copy_from_slice(&pixel);
        }
    }

    /// The pixels with their colours as they are and the alpha beside them (not multiplied in),
    /// as the overlay takes them.
    pub fn pixels(&self) -> Vec<[u8; 4]> {
        // Neighbours are mostly alike, and the division is the slow part.
        let (mut last, mut out) = ([0u8; 4], [0u8; 4]);
        self.px
            .chunks_exact(4)
            .map(|p| {
                let now = [p[0], p[1], p[2], p[3]];
                if now != last {
                    last = now;
                    let a = u32::from(now[3]);
                    let plain = |c: u8| ((u32::from(c) * 255 + a / 2) / a).min(255) as u8;
                    out = if a == 0 { [0; 4] } else { [plain(now[0]), plain(now[1]), plain(now[2]), now[3]] };
                }
                out
            })
            .collect()
    }

    /// `color` at `alpha` over what is there, at one pixel.
    pub fn put(&mut self, x: i32, y: i32, [r, g, b]: [u8; 3], alpha: f32) {
        if x < 0 || y < 0 || x >= self.w as i32 || y >= self.h as i32 || alpha <= 0.0 {
            return;
        }
        let a = alpha.min(1.0);
        let i = ((y as u32 * self.w + x as u32) * 4) as usize;
        let keep = 1.0 - a;
        let p = &mut self.px[i..i + 4];
        p[0] = (f32::from(r) * a + f32::from(p[0]) * keep).round() as u8;
        p[1] = (f32::from(g) * a + f32::from(p[1]) * keep).round() as u8;
        p[2] = (f32::from(b) * a + f32::from(p[2]) * keep).round() as u8;
        p[3] = (255.0 * a + f32::from(p[3]) * keep).round() as u8;
    }

    /// `text` of `size` pixels with its baseline at `y`, starting (or ending) at `x`; returns its
    /// width.
    #[allow(clippy::too_many_arguments)]
    pub fn text(&mut self, x: f32, y: f32, size: f32, face: Face, color: [u8; 3], align: Align, text: &str) -> f32 {
        let Some(found) = mask(size, face, text) else { return 0.0 };
        let left = match align {
            Align::Left => x,
            Align::Right => x - found.advance,
        };
        #[cfg(test)]
        self.texts.push((text.to_owned(), [left, y - size * 0.72, left + found.advance, y + size * 0.22]));
        let (x0, y0) = (left.round() as i32 - 1, y.round() as i32 - found.base);
        // One soft shadow under the letters, so that they read over a bright scene through the glass.
        let off = (size / 16.0).round().max(1.0) as i32;
        for (dx, dy, c, a) in [(off, off, [0u8; 3], 0.50), (0, off, [0u8; 3], 0.25), (0, 0, color, 1.0)] {
            for yy in 0..found.h {
                for xx in 0..found.w {
                    let m = found.cover[(yy * found.w + xx) as usize];
                    if m > 0 {
                        self.put(x0 + xx as i32 + dx, y0 + yy as i32 + dy, c, a * f32::from(m) / 255.0);
                    }
                }
            }
        }
        found.advance
    }
}

/// How wide `text` is, in pixels: only measured, not drawn.
pub fn width(size: f32, face: Face, text: &str) -> f32 {
    gdi(face, |g| g.advance(fitted(size), text))
}

fn mask(size: f32, face: Face, text: &str) -> Option<std::rc::Rc<Mask>> {
    gdi(face, |g| g.cached(size, text))
}

fn gdi<T>(face: Face, f: impl FnOnce(&mut Gdi) -> T) -> T {
    GDI.with(|g| {
        let mut g = g.borrow_mut();
        let g = g.get_or_insert_with(Gdi::new);
        g.speak(Script::shown());
        g.choose(face);
        f(g)
    })
}

/// Whether text can be drawn here at all (Windows gives what it takes, and letters come out).
pub fn ready() -> bool {
    mask(20.0, Face::Regular, "A").is_some_and(|m| m.cover.iter().any(|&c| c > 0))
}

/// The size in whole pixels a text is drawn at. Segoe UI's small letters are half as high as its
/// size: even ones put both their edges on the pixels' edges, so that small text stays crisp.
fn fitted(size: f32) -> u32 {
    if size < 25.0 { ((size / 2.0).round() as u32 * 2).max(8) } else { size.round() as u32 }
}

fn is_digit(unit: u16) -> bool {
    (u16::from(b'0')..=u16::from(b'9')).contains(&unit)
}

/// Whether a text is laid out digit by digit, so that a live figure keeps its width as it changes
/// (Segoe UI's semibold digits differ in width). Not with a surrogate pair, which must not be split.
fn tabular(face: Face, wide: &[u16]) -> bool {
    face != Face::Regular
        && wide.iter().any(|&u| is_digit(u))
        && !wide.iter().any(|u| (0xD800..0xE000).contains(u))
}

thread_local! {
    static GDI: RefCell<Option<Gdi>> = const { RefCell::new(None) };
}

/// A memory device context with a 32-bit picture to draw text into, and the fonts made so far.
struct Gdi {
    dc: windows_sys::Win32::Graphics::Gdi::HDC,
    bits: *mut u8,
    bitmap: windows_sys::Win32::Graphics::Gdi::HBITMAP,
    bw: u32,
    bh: u32,
    fonts: Vec<((Face, u32), windows_sys::Win32::Graphics::Gdi::HFONT)>,
    /// Fonts of a language shown before, deleted with the rest.
    retired: Vec<windows_sys::Win32::Graphics::Gdi::HFONT>,
    /// The letters the fonts made so far are for.
    script: Script,
    /// The face of the texts now, and which of them Windows has (each asked once).
    face: Face,
    found: std::collections::HashMap<Face, bool>,
    /// Texts drawn before (labels repeat every picture; numbers often do).
    cache: std::collections::HashMap<(Face, u32, String), std::rc::Rc<Mask>>,
}

impl Drop for Gdi {
    /// The painting thread ends with its panel: what it made is given back.
    fn drop(&mut self) {
        use windows_sys::Win32::Graphics::Gdi::{DeleteDC, DeleteObject};
        // SAFETY: our DC, deleted first so that nothing of ours is selected into a live one,
        // then the bitmap and the fonts we made; none is used after.
        unsafe {
            DeleteDC(self.dc);
            DeleteObject(self.bitmap);
            for &font in self.fonts.iter().map(|f| &f.1).chain(&self.retired) {
                DeleteObject(font);
            }
        }
    }
}

impl Gdi {
    fn new() -> Gdi {
        use windows_sys::Win32::Graphics::Gdi::*;
        let (bw, bh) = (4096u32, 512u32);
        // SAFETY: a memory DC and a DIB section of our own, selected into it for the run.
        unsafe {
            let dc = CreateCompatibleDC(std::ptr::null_mut());
            let mut bi: BITMAPINFO = std::mem::zeroed();
            bi.bmiHeader.biSize = size_of::<BITMAPINFOHEADER>() as u32;
            bi.bmiHeader.biWidth = bw as i32;
            bi.bmiHeader.biHeight = -(bh as i32);
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            let mut bits = std::ptr::null_mut();
            let bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &mut bits, std::ptr::null_mut(), 0);
            SelectObject(dc, bmp);
            SetBkMode(dc, TRANSPARENT as i32);
            SetTextColor(dc, 0x00FF_FFFF);
            Gdi {
                dc,
                bits: bits.cast(),
                bitmap: bmp,
                bw,
                bh,
                fonts: Vec::new(),
                retired: Vec::new(),
                script: Script::Latin,
                face: Face::Regular,
                found: std::collections::HashMap::new(),
                cache: std::collections::HashMap::new(),
            }
        }
    }

    /// The letters of the language shown from here on: another's fonts and texts go.
    fn speak(&mut self, script: Script) {
        if self.script == script {
            return;
        }
        self.script = script;
        self.cache.clear();
        self.found.clear();
        // (Kept selected by the DC until the next is: only their list is emptied here.)
        self.retired.extend(self.fonts.drain(..).map(|f| f.1));
    }

    /// The face for the texts from here on: `face` if Windows gives it (it gives another for a
    /// name it has not got, which is asked back), else the plain one.
    fn choose(&mut self, face: Face) {
        use windows_sys::Win32::Graphics::Gdi::GetTextFaceW;
        if face != Face::Regular && !self.found.contains_key(&face) {
            self.face = face;
            self.font(20);
            let mut name = [0u16; 64];
            // SAFETY: our DC, with the font just selected; the buffer and its length.
            let n = unsafe { GetTextFaceW(self.dc, name.len() as i32, name.as_mut_ptr()) };
            let got = String::from_utf16_lossy(&name[..(n.max(0) as usize).min(name.len())]);
            self.found.insert(face, got.trim_end_matches('\0') == face.name(self.script));
        }
        let here = self.found.get(&face) == Some(&true);
        self.face = if here { face } else { Face::Regular };
    }

    /// Selects the face of the texts now at `height` pixels.
    fn font(&mut self, height: u32) {
        use windows_sys::Win32::Graphics::Gdi::*;
        let key = (self.face, height);
        let font = match self.fonts.iter().find(|f| f.0 == key) {
            Some(f) => f.1,
            None => {
                let face: Vec<u16> = self.face.name(self.script).encode_utf16().chain([0]).collect();
                // SAFETY: a plain font creation; kept for the run.
                let f = unsafe {
                    CreateFontW(
                        -(height as i32),
                        0,
                        0,
                        0,
                        self.face.weight(self.script),
                        0,
                        0,
                        0,
                        u32::from(DEFAULT_CHARSET),
                        u32::from(OUT_TT_PRECIS),
                        u32::from(CLIP_DEFAULT_PRECIS),
                        u32::from(ANTIALIASED_QUALITY),
                        u32::from(VARIABLE_PITCH | FF_SWISS),
                        face.as_ptr(),
                    )
                };
                self.fonts.push((key, f));
                f
            }
        };
        // SAFETY: our DC and a font of ours.
        unsafe { SelectObject(self.dc, font) };
    }

    /// How many times as large a text of `size` is drawn before it is brought down: GDI fits
    /// small letters to the pixels, which opened holes in words ("Tem p"); drawn large and
    /// averaged down they keep their shapes. Less for a text too tall for the picture.
    fn times(&self, size: u32) -> u32 {
        (self.bh / (size.max(1) * 2)).clamp(1, 4)
    }

    /// Where each character of `wide` goes in the font selected when every digit takes the same
    /// room (a narrower one in its middle), and the whole width.
    fn places(&self, wide: &[u16]) -> (Vec<i32>, i32) {
        use windows_sys::Win32::Graphics::Gdi::GetTextExtentPoint32W;
        let width = |unit: u16| {
            let mut sz = windows_sys::Win32::Foundation::SIZE::default();
            // SAFETY: our DC; one character.
            unsafe { GetTextExtentPoint32W(self.dc, &unit, 1, &mut sz) };
            sz.cx.max(0)
        };
        let cell = (u16::from(b'0')..=u16::from(b'9')).map(width).max().unwrap_or(0);
        let mut x = 0;
        let places = wide
            .iter()
            .map(|&unit| {
                let own = width(unit);
                let room = if is_digit(unit) { cell } else { own };
                let at = x + (room - own) / 2;
                x += room;
                at
            })
            .collect();
        (places, x)
    }

    /// The advance [`Gdi::draw`] gives a text.
    fn advance(&mut self, size: u32, text: &str) -> f32 {
        if self.dc.is_null() || self.bits.is_null() || text.is_empty() {
            return 0.0;
        }
        let times = self.times(size);
        self.font(size * times);
        let wide: Vec<u16> = text.encode_utf16().collect();
        let long = if tabular(self.face, &wide) {
            self.places(&wide).1
        } else {
            let mut sz = windows_sys::Win32::Foundation::SIZE::default();
            // SAFETY: our DC, the string and its length.
            unsafe { windows_sys::Win32::Graphics::Gdi::GetTextExtentPoint32W(self.dc, wide.as_ptr(), wide.len() as i32, &mut sz) };
            sz.cx
        };
        long as f32 / times as f32
    }

    /// [`Gdi::draw`], kept: a text drawn before is not drawn again.
    fn cached(&mut self, size: f32, text: &str) -> Option<std::rc::Rc<Mask>> {
        let size = fitted(size);
        let key = (self.face, size, text.to_owned());
        if let Some(found) = self.cache.get(&key) {
            return Some(found.clone());
        }
        if self.cache.len() > 2000 {
            self.cache.clear();
        }
        let made = std::rc::Rc::new(self.draw(size, text)?);
        self.cache.insert(key, made.clone());
        Some(made)
    }

    fn draw(&mut self, size: u32, text: &str) -> Option<Mask> {
        use windows_sys::Win32::Graphics::Gdi::*;
        if self.dc.is_null() || self.bits.is_null() || text.is_empty() {
            return None;
        }
        let times = self.times(size);
        self.font(size * times);
        let wide: Vec<u16> = text.encode_utf16().collect();
        let mut sz = windows_sys::Win32::Foundation::SIZE::default();
        // SAFETY: our DC, its DIB's memory (bw x bh x 4 bytes), the string and its length.
        unsafe {
            GetTextExtentPoint32W(self.dc, wide.as_ptr(), wide.len() as i32, &mut sz);
            let mut metrics: TEXTMETRICW = std::mem::zeroed();
            GetTextMetricsW(self.dc, &mut metrics);
            let ascent = metrics.tmAscent.max(0) as u32;
            // Down by what puts the baseline on the lower edge of a pixel once brought down.
            let down = ascent.next_multiple_of(times) - ascent;
            let places = tabular(self.face, &wide).then(|| self.places(&wide));
            if let Some((_, total)) = &places {
                sz.cx = *total;
            }
            // The picture's size once brought down (a pixel at the left and a little room right
            // and under for what reaches past the text's own), and the large one that gives it.
            let (w, h) = (
                ((sz.cx.max(1) as u32).div_ceil(times) + 4).min(self.bw / times),
                ((sz.cy.max(1) as u32 + down).div_ceil(times) + 2).min(self.bh / times),
            );
            let (lw, lh) = (w * times, h * times);
            for row in 0..lh {
                std::ptr::write_bytes(self.bits.add((row * self.bw * 4) as usize), 0, (lw * 4) as usize);
            }
            let (x, y) = (times as i32, down as i32);
            if let Some((places, _)) = &places {
                for (unit, &at) in wide.iter().zip(places) {
                    TextOutW(self.dc, x + at, y, unit, 1);
                }
            } else {
                TextOutW(self.dc, x, y, wide.as_ptr(), wide.len() as i32);
            }
            GdiFlush();
            let mut sum = vec![0u32; (w * h) as usize];
            for row in 0..lh {
                for col in 0..lw {
                    let p = self.bits.add(((row * self.bw + col) * 4) as usize);
                    let cover = (*p).max(*p.add(1)).max(*p.add(2));
                    sum[((row / times) * w + col / times) as usize] += u32::from(cover);
                }
            }
            // (Thin strokes averaged down look faint on a dark ground: lifted a little.)
            let whole = (times * times * 255) as f32;
            let cover = sum.iter().map(|&v| ((v as f32 / whole).powf(0.85) * 255.0).round() as u8).collect();
            Some(Mask { w, h, base: ((ascent + down) / times) as i32, advance: sz.cx as f32 / times as f32, cover })
        }
    }
}
