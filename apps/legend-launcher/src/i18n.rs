// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Lightweight 6-language UI localization for the Legend Launcher.
//!
//! Supported languages: English (`en`), Deutsch (`de`), Español (`es`),
//! Français (`fr`), Português (`pt`), Polski (`pl`).
//! All strings are static `&'static str` tables with zero runtime allocations
//! and full Latin-script glyph support on both Segoe UI and egui's built-in font.

use serde::{Deserialize, Serialize};

use crate::settings_ini::HardwarePreset;

/// UI display language for the Legend Launcher.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "lowercase")]
pub enum UiLang {
    #[default]
    En,
    De,
    Es,
    Fr,
    Pt,
    Pl,
}

impl UiLang {
    pub const ALL: [Self; 6] = [Self::En, Self::De, Self::Es, Self::Fr, Self::Pt, Self::Pl];

    pub const fn original_small_card(self) -> (&'static str, &'static str) {
        match self {
            Self::En => ("Series X - Original", "Full texture detail, original streaming budget, no automatic mip cuts. Up to 4K. May stutter or run out of memory. Select Series S for safe presets."),
            Self::De => ("Series X - Original", "Volle Texturdetails, originales Streaming-Budget, kein automatischer Mip-Abzug. Bis 4K. Ruckler oder Speichermangel möglich. Sichere Presets mit Series S."),
            Self::Es => ("Series X - Original", "Texturas completas, memoria de carga original y sin reducción automática de mipmaps. Hasta 4K. Puede haber tirones o faltar memoria. Perfiles seguros en Series S."),
            Self::Fr => ("Series X - Original", "Textures complètes, budget de streaming d’origine, sans réduction automatique des mipmaps. Jusqu’à 4K. Risque de saccades ou de mémoire insuffisante. Profils sûrs avec Series S."),
            Self::Pt => ("Series X - Original", "Texturas completas, memória de streaming original, sem redução automática de mipmaps. Até 4K. Pode haver travamentos ou falta de memória. Perfis seguros na Series S."),
            Self::Pl => ("Series X - Oryginał", "Pełne tekstury, oryginalny budżet strumieniowania, bez automatycznej redukcji mipmap. Do 4K. Ryzyko zacięć lub braku pamięci. Bezpieczne profile w Series S."),
        }
    }
    /// Short uppercase code shown in the compact sidebar switcher.
    pub const fn code(self) -> &'static str {
        match self {
            Self::En => "EN",
            Self::De => "DE",
            Self::Es => "ES",
            Self::Fr => "FR",
            Self::Pt => "PT",
            Self::Pl => "PL",
        }
    }

    /// Native language name shown in the language dropdown.
    pub const fn native_name(self) -> &'static str {
        match self {
            Self::En => "English",
            Self::De => "Deutsch",
            Self::Es => "Español",
            Self::Fr => "Français",
            Self::Pt => "Português",
            Self::Pl => "Polski",
        }
    }

    /// Best-effort detection of the OS UI language on first launch.
    /// Falls back to [`UiLang::En`] when the system uses another language.
    #[cfg(windows)]
    pub fn detect_system() -> Self {
        unsafe extern "system" {
            fn GetUserDefaultUILanguage() -> u16;
        }
        // SAFETY: Standard Win32 query taking no pointers and returning a LANGID.
        let lang_id = unsafe { GetUserDefaultUILanguage() };
        Self::from_windows_primary_lang(lang_id & 0x03FF)
    }

    #[cfg(not(windows))]
    pub fn detect_system() -> Self {
        let env = std::env::var("LC_ALL")
            .or_else(|_| std::env::var("LANG"))
            .unwrap_or_default()
            .to_ascii_lowercase();
        if env.starts_with("de") {
            Self::De
        } else if env.starts_with("es") {
            Self::Es
        } else if env.starts_with("fr") {
            Self::Fr
        } else if env.starts_with("pt") {
            Self::Pt
        } else if env.starts_with("pl") {
            Self::Pl
        } else {
            Self::En
        }
    }

    /// Maps a Windows `PRIMARYLANGID` (`LANG_*`) to one of our 6 supported languages.
    pub const fn from_windows_primary_lang(primary: u16) -> Self {
        match primary {
            0x07 => Self::De, // LANG_GERMAN
            0x0A => Self::Es, // LANG_SPANISH
            0x0C => Self::Fr, // LANG_FRENCH
            0x16 => Self::Pt, // LANG_PORTUGUESE
            0x15 => Self::Pl, // LANG_POLISH
            _ => Self::En,
        }
    }
}

/// Plain-language, benefit-only explanation shown when clicking `?` on a preset.
#[derive(Debug, Clone, Copy)]
pub struct PresetBenefits {
    pub tagline: &'static str,
    pub points: [&'static str; 3],
}

/// Complete localized UI copy for one language.
#[derive(Debug, Clone, Copy)]
pub struct Strings {
    // Sidebar navigation
    pub nav_play: &'static str,
    pub nav_graphics: &'static str,
    pub nav_saves: &'static str,
    pub nav_system: &'static str,
    pub nav_logs_updates: &'static str,
    pub sidebar_by_fac: &'static str,
    pub sidebar_join_fluxer: &'static str,
    pub sidebar_fluxer_sub: &'static str,
    pub sidebar_updates: &'static str,
    pub sidebar_language: &'static str,

    // Bottom action bar & quick menu
    pub btn_play: &'static str,
    pub btn_save: &'static str,
    pub status_finish_setup: &'static str,
    pub status_ready_prefix: &'static str,
    pub quick_preview_c64: &'static str,
    pub quick_c64_open: &'static str,
    pub quick_rescan: &'static str,
    pub quick_open_data: &'static str,
    pub quick_open_logs: &'static str,
    /// Said while the hardware check is on its way; nothing that needs the card is done until then.
    pub probe_checking: &'static str,
    /// The hardware check ended without a result (its reason follows on a line of its own).
    pub probe_failed: &'static str,

    // First-run setup checklist (when game_exe not yet selected)
    pub setup_title: &'static str,
    pub setup_subtitle: &'static str,
    pub setup_step1_title: &'static str,
    pub setup_step1_desc: &'static str,
    pub setup_step1_btn: &'static str,
    pub setup_step2_title: &'static str,
    pub setup_step3_title: &'static str,
    pub setup_step3_desc: &'static str,
    pub setup_step3_btn: &'static str,
    pub setup_step4_title: &'static str,
    pub setup_step4_desc: &'static str,
    pub setup_nv_note: &'static str,
    pub setup_check_btn: &'static str,

    // Ready Play dashboard
    pub play_title: &'static str,
    pub play_subtitle: &'static str,
    pub play_game_verified: &'static str,
    pub play_change_btn: &'static str,
    pub presets_heading: &'static str,
    pub presets_hint: &'static str,
    pub btn_apply: &'static str,
    pub badge_active: &'static str,
    pub help_tooltip: &'static str,
    pub help_modal_heading: &'static str,
    pub help_modal_apply: &'static str,
    pub btn_close: &'static str,
    pub summary_heading: &'static str,

    // Graphics page
    pub gfx_title: &'static str,
    pub gfx_subtitle: &'static str,
    pub gfx_sec_display: &'static str,
    pub gfx_sec_pacing: &'static str,
    pub gfx_sec_quality: &'static str,
    pub gfx_sec_libs: &'static str,
    pub gfx_reset_auto: &'static str,
    pub gfx_reload: &'static str,
    pub gfx_save_ini: &'static str,

    // Saves & Import page
    pub saves_title: &'static str,
    pub saves_subtitle: &'static str,
    pub saves_sec_import: &'static str,
    pub saves_import_desc: &'static str,
    pub saves_import_btn: &'static str,
    pub saves_open_backups: &'static str,
    pub saves_open_data: &'static str,
    pub saves_sec_health: &'static str,
    pub saves_health_ok: &'static str,
    pub saves_health_warn: &'static str,
    pub saves_clean_btn: &'static str,
    pub saves_ignore_btn: &'static str,

    // System page
    pub sys_title: &'static str,
    pub sys_subtitle: &'static str,
    pub sys_sec_paths: &'static str,
    pub sys_sec_guard: &'static str,
    pub sys_sec_cache: &'static str,
    pub sys_choose_cache: &'static str,
    pub sys_reset_default: &'static str,
    pub sys_open_cache: &'static str,
    pub sys_clear_shaders: &'static str,
    pub sys_clear_pipelines: &'static str,
    pub sys_fix_nv_heap: &'static str,
    pub heap_required: &'static str,
    pub heap_prompt: &'static str,
    pub heap_blocked: &'static str,
    pub heap_cancelled: &'static str,
    pub heap_verified: &'static str,
    pub sys_rescan_btn: &'static str,

    // Logs & Updates page
    pub logs_title: &'static str,
    pub logs_subtitle: &'static str,
    pub logs_sec_diag: &'static str,
    pub logs_package_btn: &'static str,
    pub logs_packaging_btn: &'static str,
    pub logs_open_btn: &'static str,
    pub logs_sec_updates: &'static str,
    pub logs_check_now: &'static str,
    pub logs_check_startup: &'static str,
    pub logs_sec_credits: &'static str,
    pub logs_download_install: &'static str,
    pub logs_open_github: &'static str,
}

pub const fn strings(lang: UiLang) -> &'static Strings {
    match lang {
        UiLang::En => &EN,
        UiLang::De => &DE,
        UiLang::Es => &ES,
        UiLang::Fr => &FR,
        UiLang::Pt => &PT,
        UiLang::Pl => &PL,
    }
}

/// Explanation in the space of the unavailable Quality preset.
pub const fn series_limit(lang: UiLang, series_s_only: bool) -> &'static str {
    match (lang, series_s_only) {
        (UiLang::En, true) => "Series X Original is available in Graphics. Legend Quality is unavailable.",
        (UiLang::De, true) => "Series X Original ist unter Grafik verfügbar. Legend Quality ist gesperrt.",
        (UiLang::Fr, true) => "Series X Original est dans Graphismes. Legend Quality est indisponible.",
        (UiLang::Es, true) => "Series X Original está en Gráficos. Legend Quality no está disponible.",
        (UiLang::Pt, true) => "Series X Original está em Gráficos. Legend Quality não está disponível.",
        (UiLang::Pl, true) => "Series X Oryginał jest w Grafice. Legend Quality jest niedostępny.",
        (UiLang::En, false) => "Legend Quality requires a 16 GB class graphics card.",
        (UiLang::De, false) => "Legend Quality erfordert eine Grafikkarte der 16-GB-Klasse.",
        (UiLang::Fr, false) => "Legend Quality nécessite une carte graphique de classe 16 Go.",
        (UiLang::Es, false) => "Legend Quality requiere una tarjeta gráfica de la clase de 16 GB.",
        (UiLang::Pt, false) => "Legend Quality exige uma placa de vídeo da classe de 16 GB.",
        (UiLang::Pl, false) => "Legend Quality wymaga karty graficznej klasy 16 GB.",
    }
}

/// One-line subtitle directly under each preset title.
pub const fn preset_subtitle(preset: HardwarePreset, lang: UiLang) -> &'static str {
    match (preset, lang) {
        (HardwarePreset::AutoRecommended, UiLang::En) => "Optimal balance for your GPU & monitor",
        (HardwarePreset::AutoRecommended, UiLang::De) => "Auf Grafikkarte und Monitor abgestimmt",
        (HardwarePreset::AutoRecommended, UiLang::Es) => "Equilibrio óptimo para tu GPU y monitor",
        (HardwarePreset::AutoRecommended, UiLang::Fr) => "Équilibre optimal pour votre GPU et écran",
        (HardwarePreset::AutoRecommended, UiLang::Pt) => "Equilíbrio ideal para sua GPU e monitor",
        (HardwarePreset::AutoRecommended, UiLang::Pl) => "Optymalny balans dla GPU i monitora",

        (HardwarePreset::HighQualitySeriesX1440p, UiLang::En) => "Highest safe visual quality within your VRAM limit",
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::De) => "Höchste sichere Bildqualität innerhalb deines VRAM-Limits",
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::Es) => "Máxima calidad visual segura dentro de tu límite de VRAM",
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::Fr) => "Qualité visuelle maximale sûre dans la limite de votre VRAM",
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::Pt) => "Máxima qualidade visual segura dentro do limite da sua VRAM",
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::Pl) => "Najwyższa bezpieczna jakość obrazu w limicie pamięci VRAM",

        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::En) => "Extra VRAM headroom · Series S · 1080p · 60 FPS cap",
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::De) => "Extra-VRAM-Reserve · Series S · 1080p · 60-FPS-Limit",
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::Es) => "Margen extra de VRAM · Series S · 1080p · límite 60 FPS",
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::Fr) => "Marge VRAM supplémentaire · Series S · 1080p · 60 FPS max",
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::Pt) => "Folga extra de VRAM · Series S · 1080p · limite 60 FPS",
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::Pl) => "Dodatkowy zapas VRAM · Series S · 1080p · limit 60 FPS",

        (HardwarePreset::Performance, UiLang::En) => "Performance scaling · Frame generation off",
        (HardwarePreset::Performance, UiLang::De) => "Performance-Skalierung · FG aus",
        (HardwarePreset::Performance, UiLang::Es) => "Escala Rendimiento · FG desactivado",
        (HardwarePreset::Performance, UiLang::Fr) => "Mode Performance · FG désactivée",
        (HardwarePreset::Performance, UiLang::Pt) => "Modo Desempenho · FG desativada",
        (HardwarePreset::Performance, UiLang::Pl) => "Tryb Wydajność · FG wyłączone",

        (HardwarePreset::LowLatency, UiLang::En) => "Performance scale · Reflex Boost · FG Off · 144+ FPS cap",
        (HardwarePreset::LowLatency, UiLang::De) => "Performance-Skala · Reflex Boost · FG Aus · 144+-FPS-Limit",
        (HardwarePreset::LowLatency, UiLang::Es) => "Escala Rendimiento · Reflex Boost · FG Off · límite 144+ FPS",
        (HardwarePreset::LowLatency, UiLang::Fr) => "Échelle Perf · Reflex Boost · FG Désactivé · 144+ FPS max",
        (HardwarePreset::LowLatency, UiLang::Pt) => "Escala Desempenho · Reflex Boost · FG Off · limite 144+ FPS",
        (HardwarePreset::LowLatency, UiLang::Pl) => "Skala Wydajność · Reflex Boost · FG Wył · limit 144+ FPS",

        (HardwarePreset::MaxFps, UiLang::En) => "Series S · Performance · lowest effects",
        (HardwarePreset::MaxFps, UiLang::De) => "Series S · Performance · Effekte minimal",
        (HardwarePreset::MaxFps, UiLang::Es) => "Series S · Rendimiento · efectos mínimos",
        (HardwarePreset::MaxFps, UiLang::Fr) => "Series S · Performance · effets minimaux",
        (HardwarePreset::MaxFps, UiLang::Pt) => "Series S · Desempenho · efeitos mínimos",
        (HardwarePreset::MaxFps, UiLang::Pl) => "Series S · Wydajność · efekty minimalne",
    }
}

/// Pure, jargon-free player benefits displayed when clicking `?` on a preset.
pub const fn preset_benefits(preset: HardwarePreset, lang: UiLang) -> PresetBenefits {
    match (preset, lang) {
        // 1. Legend Series X
        (HardwarePreset::AutoRecommended, UiLang::En) => PresetBenefits {
            tagline: "The effortless sweet spot — just hit Play.",
            points: [
                "Crisp visuals and smooth motion automatically matched to your PC and screen.",
                "Built-in stability protection helps prevent crashes and sudden slowdowns.",
                "Zero tweaking required — balanced comfort right from your first launch.",
            ],
        },
        (HardwarePreset::AutoRecommended, UiLang::De) => PresetBenefits {
            tagline: "Der entspannte Allrounder — einfach auf Spielen klicken.",
            points: [
                "Scharfes Bild und flüssiger Ablauf, automatisch passend zu deinem PC und Bildschirm.",
                "Eingebauter Stabilitätsschutz hilft, Abstürze und plötzliche Hänger zu vermeiden.",
                "Kein Herumprobieren nötig — sofort ein rundes Spielgefühl ab dem ersten Start.",
            ],
        },
        (HardwarePreset::AutoRecommended, UiLang::Es) => PresetBenefits {
            tagline: "El punto dulce sin esfuerzo — solo pulsa Jugar.",
            points: [
                "Imagen nítida y movimiento fluido ajustados automáticamente a tu PC y pantalla.",
                "Protección integrada para evitar cierres inesperados y tirones bruscos.",
                "Sin complicaciones: gran equilibrio visual y fluidez desde el primer minuto.",
            ],
        },
        (HardwarePreset::AutoRecommended, UiLang::Fr) => PresetBenefits {
            tagline: "Le meilleur équilibre sans effort — cliquez et jouez.",
            points: [
                "Image nette et fluidité adaptées automatiquement à votre PC et votre écran.",
                "Protection intégrée contre les plantages et les ralentissements soudains.",
                "Aucun réglage complexe nécessaire : tout fonctionne idéalement dès le départ.",
            ],
        },
        (HardwarePreset::AutoRecommended, UiLang::Pt) => PresetBenefits {
            tagline: "O equilíbrio perfeito sem esforço — é só clicar em Jogar.",
            points: [
                "Imagem nítida e movimento fluido ajustados automaticamente ao seu PC e monitor.",
                "Proteção integrada para evitar travamentos e quedas bruscas durante o jogo.",
                "Sem precisar mexer em nada: ótima experiência logo na primeira vez.",
            ],
        },
        (HardwarePreset::AutoRecommended, UiLang::Pl) => PresetBenefits {
            tagline: "Złoty środek bez wysiłku — po prostu kliknij Graj.",
            points: [
                "Ostry obraz i płynna rozgrywka automatycznie dopasowane do Twojego PC i ekranu.",
                "Wbudowana ochrona stabilności pomaga uniknąć zawieszeń i nagłych przycięć.",
                "Zero kombinowania — świetny balans od samego pierwszego uruchomienia.",
            ],
        },

        // 2. Legend Series X Pro
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::En) => PresetBenefits {
            tagline: "Vice City at its sharpest, cleanest, and most scenic.",
            points: [
                "Brings out the finest textures, cleanest edges, and richest world details.",
                "Ideal for soaking in sunsets, neon reflections, and wide city views.",
                "Still stays comfortably within what your graphics card can handle cleanly.",
            ],
        },
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::De) => PresetBenefits {
            tagline: "Vice City so scharf, klar und detailreich wie möglich.",
            points: [
                "Holt die feinsten Oberflächen, saubersten Kanten und vollsten Weltdetails heraus.",
                "Perfekt, wenn du Sonnenuntergänge, Neon-Spiegelungen und die Stadt genießen willst.",
                "Bleibt dabei bewusst im sicheren Wohlfühlbereich deiner Grafikkarte.",
            ],
        },
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::Es) => PresetBenefits {
            tagline: "Vice City con la máxima nitidez y riqueza visual.",
            points: [
                "Resalta las texturas más finas, bordes más limpios y cada detalle del mundo.",
                "Ideal para disfrutar atardeceres, reflejos de neón y vistas panorámicas.",
                "Se mantiene siempre dentro de un margen seguro para tu tarjeta gráfica.",
            ],
        },
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::Fr) => PresetBenefits {
            tagline: "Vice City dans toute sa netteté et sa richesse visuelle.",
            points: [
                "Révèle les textures les plus fines, des contours propres et un monde très détaillé.",
                "Idéal pour profiter des couchers de soleil, des néons et des panoramas.",
                "Reste dans la zone de confort de votre carte graphique pour jouer sereinement.",
            ],
        },
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::Pt) => PresetBenefits {
            tagline: "Vice City no auge da nitidez e dos detalhes.",
            points: [
                "Destaca texturas mais ricas, bordas limpas e todos os detalhes do cenário.",
                "Perfeito para curtir pores do sol, reflexos de neon e vistas da cidade.",
                "Mantém tudo dentro de uma faixa segura para a sua placa de vídeo.",
            ],
        },
        (HardwarePreset::HighQualitySeriesX1440p, UiLang::Pl) => PresetBenefits {
            tagline: "Vice City w najbardziej ostrym i bogatym wydaniu.",
            points: [
                "Wydobywa najdrobniejsze detale świata, czyste krawędzie i najwyższą wyrazistość.",
                "Idealne do podziwiania zachodów słońca, neonów i panoramy miasta.",
                "Nadal pozostaje w bezpiecznym zakresie możliwości Twojej karty graficznej.",
            ],
        },

        // 3. Legend Series S
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::En) => PresetBenefits {
            tagline: "Calm, rock-solid comfort for long, worry-free sessions.",
            points: [
                "Extra breathing room keeps pacing steady even in the busiest neighborhoods.",
                "Great for mid-range PCs, laptops, or marathon sessions without sudden hiccups.",
                "Prioritizes clean sound and reliable stability from start to finish.",
            ],
        },
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::De) => PresetBenefits {
            tagline: "Ruhiger, felsenfester Komfort für lange, entspannte Sessions.",
            points: [
                "Zusätzliche Sicherheitsreserve hält das Spielgefühl selbst in vollen Stadtteilen ruhig.",
                "Super für Mittelklasse-PCs, Laptops oder lange Spielabende ohne plötzliche Aussetzer.",
                "Sorgt für sauberen Ton und verlässliche Ruhe von Anfang bis Ende.",
            ],
        },
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::Es) => PresetBenefits {
            tagline: "Comodidad sólida y tranquila para sesiones largas sin sustos.",
            points: [
                "Margen adicional para mantener un ritmo constante incluso en zonas concurridas.",
                "Excelente para PCs de gama media, portátiles o partidas largas sin interrupciones.",
                "Prioriza un sonido limpio y una estabilidad fiable de principio a fin.",
            ],
        },
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::Fr) => PresetBenefits {
            tagline: "Confort calme et ultra-stable pour de longues sessions.",
            points: [
                "Une marge supplémentaire garde une cadence régulière même en plein centre-ville.",
                "Parfait pour les PC milieu de gamme, portables ou longues soirées sans accroc.",
                "Privilégie un son propre et une tranquillité constante du début à la fin.",
            ],
        },
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::Pt) => PresetBenefits {
            tagline: "Conforto firme e tranquilo para longas sessões sem dor de cabeça.",
            points: [
                "Folga extra mantém o ritmo constante mesmo nas áreas mais movimentadas.",
                "Ótimo para PCs intermediários, notebooks ou jogatinas longas sem engasgos.",
                "Garante áudio limpo e estabilidade confiável do começo ao fim.",
            ],
        },
        (HardwarePreset::Vram8GbSafeSeriesS, UiLang::Pl) => PresetBenefits {
            tagline: "Spokojny, niezawodny komfort na długie sesje bez stresu.",
            points: [
                "Dodatkowy zapas utrzymuje równe tempo gry nawet w zatłoczonych dzielnicach.",
                "Świetne dla średniej klasy PC, laptopów i wielogodzinnego grania bez niespodzianek.",
                "Stawia na czysty dźwięk i pewną stabilność od startu do końca.",
            ],
        },

        (HardwarePreset::Performance, UiLang::En) => PresetBenefits {
            tagline: "Prioritise frame rate",
            points: [
                "Series S uses less detail than Series X, especially for distant objects.",
                "Performance mode renders fewer pixels before upscaling. This can soften fine detail.",
                "Frame generation and motion blur are off. NVIDIA cards use Reflex Boost.",
            ],
        },
        (HardwarePreset::Performance, UiLang::De) => PresetBenefits {
            tagline: "Mehr Bilder pro Sekunde",
            points: [
                "Series S zeigt weniger Details als Series X, vor allem in der Ferne.",
                "Im Performance-Modus wird das Bild aus weniger Pixeln hochskaliert. Feine Details können weicher wirken.",
                "Zwischenbilder und Bewegungsunschärfe sind aus. NVIDIA-Karten nutzen Reflex Boost.",
            ],
        },
        (HardwarePreset::Performance, UiLang::Es) => PresetBenefits {
            tagline: "Prioriza los FPS",
            points: [
                "Series S muestra menos detalle que Series X, sobre todo a distancia.",
                "El modo Rendimiento reescala una imagen de menor resolución. Los detalles finos pueden perder nitidez.",
                "Se desactivan la generación de fotogramas y el desenfoque de movimiento. Las tarjetas NVIDIA usan Reflex Boost.",
            ],
        },
        (HardwarePreset::Performance, UiLang::Fr) => PresetBenefits {
            tagline: "Priorité à la fluidité",
            points: [
                "La Series S affiche moins de détails que la Series X, surtout au loin.",
                "Le mode Performance agrandit une image de plus faible résolution. Les détails fins peuvent perdre en netteté.",
                "La génération d’images et le flou de mouvement sont désactivés. Les cartes NVIDIA utilisent Reflex Boost.",
            ],
        },
        (HardwarePreset::Performance, UiLang::Pt) => PresetBenefits {
            tagline: "Prioridade à taxa de quadros",
            points: [
                "O perfil Series S exibe menos detalhes que o Series X, principalmente à distância.",
                "O modo Desempenho amplia uma imagem de resolução menor. Detalhes finos podem perder nitidez.",
                "A geração de quadros e o desfoque de movimento ficam desativados. Placas NVIDIA usam Reflex Boost.",
            ],
        },
        (HardwarePreset::Performance, UiLang::Pl) => PresetBenefits {
            tagline: "Priorytet liczby klatek",
            points: [
                "Profil Series S wyświetla mniej szczegółów niż Series X, zwłaszcza w oddali.",
                "Tryb Wydajność skaluje obraz z niższej rozdzielczości. Drobne szczegóły mogą stracić ostrość.",
                "Generowanie klatek i rozmycie ruchu są wyłączone. Karty NVIDIA korzystają z Reflex Boost.",
            ],
        },

        // 4. Legend Boost
        (HardwarePreset::LowLatency, UiLang::En) => PresetBenefits {
            tagline: "Fastest response and lightest feel in fast action.",
            points: [
                "Noticeably snappier camera and steering when driving fast or in action.",
                "Extra speed headroom keeps crowded streets feeling nimble and fluid.",
                "Direct, immediate control with zero artificial delay.",
            ],
        },
        (HardwarePreset::LowLatency, UiLang::De) => PresetBenefits {
            tagline: "Direkteste Reaktion und leichtestes Spielgefühl in der Action.",
            points: [
                "Spürbar flinkere Kamera und Lenkung bei schnellen Fahrten und Verfolgungen.",
                "Zusätzliche Geschwindigkeitsreserve hält volle Straßen leichtfüßig und direkt.",
                "Unmittelbare Steuerung ohne künstliche Verzögerung.",
            ],
        },
        (HardwarePreset::LowLatency, UiLang::Es) => PresetBenefits {
            tagline: "Respuesta más rápida y sensación más ágil en plena acción.",
            points: [
                "Cámara y conducción notablemente más ágiles en persecuciones y curvas rápidas.",
                "Más holgura de fluidez para que las calles llenas se sientan ligeras.",
                "Control directo e inmediato sin retraso artificial.",
            ],
        },
        (HardwarePreset::LowLatency, UiLang::Fr) => PresetBenefits {
            tagline: "Réactivité maximale et sensation ultra-légère dans l'action.",
            points: [
                "Caméra et conduite nettement plus vives lors des courses-poursuites.",
                "Plus de fluidité pour garder des rues animées toujours réactives.",
                "Contrôle direct et immédiat sans latence artificielle.",
            ],
        },
        (HardwarePreset::LowLatency, UiLang::Pt) => PresetBenefits {
            tagline: "Resposta mais rápida e sensação super leve na ação.",
            points: [
                "Câmera e direção visivelmente mais ágeis em perseguições e alta velocidade.",
                "Mais folga de fluidez para ruas movimentadas parecerem sempre leves.",
                "Controle direto e imediato sem atraso artificial.",
            ],
        },
        (HardwarePreset::LowLatency, UiLang::Pl) => PresetBenefits {
            tagline: "Najszybsza reakcja i najlżejsze odczucie w dynamicznej akcji.",
            points: [
                "Wyraźnie szybsza kamera i sterowanie podczas szybkiej jazdy i pościgów.",
                "Dodatkowy zapas płynności sprawia, że zatłoczone ulice są lekkie i żwawe.",
                "Bezpośrednia, natychmiastowa kontrola bez sztucznego opóźnienia.",
            ],
        },

        // 5. Legend Max FPS
        (HardwarePreset::MaxFps, UiLang::En) => PresetBenefits {
            tagline: "The most frames per second, picture second.",
            points: [
                "The game's own effects are set to the fast side. Only its indirect light is not: it would flicker.",
                "Streets, traffic and people stay complete. Shadows, light and water look simpler.",
                "Choose another preset and the effects return to the game's defaults.",
            ],
        },
        (HardwarePreset::MaxFps, UiLang::De) => PresetBenefits {
            tagline: "So viele Bilder pro Sekunde wie möglich, die Optik kommt danach.",
            points: [
                "Die Effekte des Spiels stehen auf der schnellen Seite. Nur das indirekte Licht nicht, es würde flackern.",
                "Straßen, Verkehr und Passanten bleiben vollständig. Schatten, Licht und Wasser werden schlichter.",
                "Mit einem anderen Preset stehen die Effekte wieder auf den Standardwerten des Spiels.",
            ],
        },
        (HardwarePreset::MaxFps, UiLang::Es) => PresetBenefits {
            tagline: "El máximo de imágenes por segundo, la imagen va después.",
            points: [
                "Los efectos del propio juego quedan en el lado rápido. Solo la luz indirecta no: parpadearía.",
                "Calles, tráfico y peatones siguen completos. Sombras, luz y agua se ven más sencillas.",
                "Al elegir otro preajuste, los efectos vuelven a los valores del juego.",
            ],
        },
        (HardwarePreset::MaxFps, UiLang::Fr) => PresetBenefits {
            tagline: "Le plus d'images par seconde, le rendu passe ensuite.",
            points: [
                "Les effets du jeu sont réglés du côté rapide. Seule la lumière indirecte ne l'est pas : elle scintillerait.",
                "Rues, circulation et passants restent complets. Ombres, lumière et eau sont plus simples.",
                "Avec un autre préréglage, les effets reviennent aux valeurs du jeu.",
            ],
        },
        (HardwarePreset::MaxFps, UiLang::Pt) => PresetBenefits {
            tagline: "O máximo de quadros por segundo, a imagem vem depois.",
            points: [
                "Os efeitos do próprio jogo ficam no lado rápido. Só a luz indireta não: ela piscaria.",
                "Ruas, trânsito e pedestres continuam completos. Sombras, luz e água ficam mais simples.",
                "Ao escolher outra predefinição, os efeitos voltam aos valores do jogo.",
            ],
        },
        (HardwarePreset::MaxFps, UiLang::Pl) => PresetBenefits {
            tagline: "Jak najwięcej klatek na sekundę, obraz na drugim miejscu.",
            points: [
                "Efekty samej gry są ustawione na szybką stronę. Wyjątkiem jest światło pośrednie, bo by migotało.",
                "Ulice, ruch i przechodnie pozostają w komplecie. Cienie, światło i woda są prostsze.",
                "Po wybraniu innego ustawienia efekty wracają do wartości domyślnych gry.",
            ],
        },
    }
}

const EN: Strings = Strings {
    nav_play: "Play",
    nav_graphics: "Graphics",
    nav_saves: "Saves & Import",
    nav_system: "System",
    nav_logs_updates: "Logs & Updates",
    sidebar_by_fac: "FIDELITY FIRST · FAC",
    sidebar_join_fluxer: "Join Fluxer",
    sidebar_fluxer_sub: "FAC Community",
    sidebar_updates: "Updates",
    sidebar_language: "Language",

    btn_play: "Play",
    btn_save: "Save",
    status_finish_setup: "Finish setup to play",
    status_ready_prefix: "Ready",
    quick_preview_c64: "Preview C64 Intro",
    quick_c64_open: "C64 Intro Open...",
    quick_rescan: "Rescan Hardware",
    quick_open_data: "Open Data Folder",
    quick_open_logs: "Open Logs Folder",
    probe_checking: "Checking hardware…",
    probe_failed: "The hardware check ended without a result. Rescan to try again.",

    setup_title: "Set up Legend",
    setup_subtitle: "Legend detects almost everything automatically.",
    setup_step1_title: "Select your game executable",
    setup_step1_desc: "Pick game_scarlett_master.exe — Legend treats the game folder strictly read-only.",
    setup_step1_btn: "Choose File...",
    setup_step2_title: "Legend Core found",
    setup_step3_title: "Import saves & settings",
    setup_step3_desc: "Optional — safely copy saves from another Legend or larp installation.",
    setup_step3_btn: "Import...",
    setup_step4_title: "Pick a preset & prepare shaders",
    setup_step4_desc: "The recommended preset is tuned for your PC.",
    setup_nv_note: "NVIDIA Shader Heap profile — check under \"System\" to prevent long-session crashes.",
    setup_check_btn: "Check",

    play_title: "Play Legend",
    play_subtitle: "Pick a preset that matches your mood, or launch directly with your current setup.",
    play_game_verified: "Game folder verified (read-only)",
    play_change_btn: "Change...",
    presets_heading: "Presets",
    presets_hint: "Click ? on any preset to see its benefits in plain language.",
    btn_apply: "Apply",
    badge_active: "Active",
    help_tooltip: "What are the benefits?",
    help_modal_heading: "Why choose this preset?",
    help_modal_apply: "Use this preset",
    btn_close: "Close",
    summary_heading: "Active Setup",

    gfx_title: "Graphics & Audio",
    gfx_subtitle: "Changes save automatically and stay protected by Legend's Stability Guard.",
    gfx_sec_display: "Display & Upscaling",
    gfx_sec_pacing: "Frame Pacing, Reflex & Frame Generation",
    gfx_sec_quality: "Quality, Camera, HUD & Audio",
    gfx_sec_libs: "Detected Upscaler & Frame-Gen Libraries",
    gfx_reset_auto: "Reset to Auto",
    gfx_reload: "Reload Disk",
    gfx_save_ini: "Save settings.ini",

    saves_title: "Saves, Settings & Backups",
    saves_subtitle: "Import from other installations or clean foreign overrides with verified backups.",
    saves_sec_import: "Import Saves & Settings",
    saves_import_desc: "Bring savegames, settings.ini and controls.ini over from another Legend or larp installation. The source is only read, and anything replaced is backed up first.",
    saves_import_btn: "Import from Another Install...",
    saves_open_backups: "Open Backups",
    saves_open_data: "Open Data Folder",
    saves_sec_health: "settings.ini Health Check",
    saves_health_ok: "Your settings.ini is clean — no foreign keys or risky low-VRAM overrides detected.",
    saves_health_warn: "Foreign or risky overrides detected in settings.ini. Clean safely with a verified backup first.",
    saves_clean_btn: "Clean (Backup First)...",
    saves_ignore_btn: "Ignore",

    sys_title: "System & Cache",
    sys_subtitle: "Storage paths, automatic crash guards, and shader/pipeline cache tools.",
    sys_sec_paths: "Storage & Runtime Paths",
    sys_sec_guard: "Automatic Stability Guard",
    sys_sec_cache: "Shader & Pipeline Cache",
    sys_choose_cache: "Choose Cache Folder...",
    sys_reset_default: "Reset Default",
    sys_open_cache: "Open Cache",
    sys_clear_shaders: "Clear Shaders",
    sys_clear_pipelines: "Clear Pipelines",
    sys_fix_nv_heap: "Fix NVIDIA Shader Heap (2048 MiB)",
    heap_required: "Check NVIDIA profile before launch",
    heap_prompt: "A small NVIDIA shader heap may cause crashes after a driver update. Set this driver profile to 2048 MiB permanently? This also applies to other apps sharing this profile. Windows may ask for permission.",
    heap_blocked: "Launch stopped. Could not verify the NVIDIA profile. Check it and retry.",
    heap_cancelled: "NVIDIA repair cancelled. Game not started.",
    heap_verified: "NVIDIA shader heap verified at 2048 MiB or more.",
    sys_rescan_btn: "Rescan System",

    logs_title: "Logs, Updates & Credits",
    logs_subtitle: "Diagnostic bundles, SHA-256 verified GitHub updates, and open-source foundations.",
    logs_sec_diag: "Diagnostic Logs",
    logs_package_btn: "Package Logs (ZIP)",
    logs_packaging_btn: "Packaging Logs...",
    logs_open_btn: "Open Logs Folder",
    logs_sec_updates: "Verified GitHub Updates",
    logs_check_now: "Check Now",
    logs_check_startup: "Check GitHub releases on startup",
    logs_sec_credits: "Credits & GPL-3.0-or-later License",
    logs_download_install: "Download & Install Update",
    logs_open_github: "Open on GitHub",
};

const DE: Strings = Strings {
    nav_play: "Spielen",
    nav_graphics: "Grafik",
    nav_saves: "Spielstände",
    nav_system: "System",
    nav_logs_updates: "Protokolle & Updates",
    sidebar_by_fac: "FIDELITY FIRST · FAC",
    sidebar_join_fluxer: "Fluxer beitreten",
    sidebar_fluxer_sub: "FAC-Community",
    sidebar_updates: "Aktualisieren",
    sidebar_language: "Sprache",

    btn_play: "Spielen",
    btn_save: "Speichern",
    status_finish_setup: "Schließe die Einrichtung ab, um zu spielen",
    status_ready_prefix: "Bereit",
    quick_preview_c64: "C64-Intro Vorschau",
    quick_c64_open: "C64-Intro läuft...",
    quick_rescan: "Hardware neu prüfen",
    quick_open_data: "Datenordner öffnen",
    quick_open_logs: "Protokolle öffnen",
    probe_checking: "Hardware wird geprüft …",
    probe_failed: "Die Hardwareprüfung endete ohne Ergebnis. Prüfe die Hardware neu, um es noch einmal zu versuchen.",

    setup_title: "Legend einrichten",
    setup_subtitle: "Legend erkennt das meiste automatisch.",
    setup_step1_title: "Wähle deine Spiel-Datei",
    setup_step1_desc: "Wähle game_scarlett_master.exe — Legend fasst den Spielordner niemals schreibend an.",
    setup_step1_btn: "Datei auswählen...",
    setup_step2_title: "Legend Core gefunden",
    setup_step3_title: "Spielstände übernehmen",
    setup_step3_desc: "Optional — kopiere Spielstände sicher aus einer anderen Legend- oder larp-Installation.",
    setup_step3_btn: "Importieren...",
    setup_step4_title: "Preset wählen & Shader vorbereiten",
    setup_step4_desc: "Das empfohlene Profil ist auf deinen PC abgestimmt.",
    setup_nv_note: "NVIDIA-Profil für den Shader-Cache — unter „System“ prüfen, um Abstürze zu vermeiden.",
    setup_check_btn: "Prüfen",

    play_title: "Legend spielen",
    play_subtitle: "Wähle ein Preset nach deinem Geschmack oder starte direkt mit deiner Einrichtung.",
    play_game_verified: "Spielordner geprüft (schreibgeschützt)",
    play_change_btn: "Ändern...",
    presets_heading: "Presets",
    presets_hint: "Klicke auf ? bei einem Preset, um einfach und klar seine Vorteile zu sehen.",
    btn_apply: "Aktivieren",
    badge_active: "Aktiv",
    help_tooltip: "Was sind die Vorteile?",
    help_modal_heading: "Was bringt dir dieses Preset?",
    help_modal_apply: "Dieses Preset nutzen",
    btn_close: "Schließen",
    summary_heading: "Aktuelle Einrichtung",

    gfx_title: "Grafik & Audio",
    gfx_subtitle: "Änderungen werden automatisch gespeichert und vom Stabilitätsschutz abgesichert.",
    gfx_sec_display: "Anzeige & Upscaling",
    gfx_sec_pacing: "Bildrate, Reflex & Frame Generation",
    gfx_sec_quality: "Qualität, Kamera, HUD & Audio",
    gfx_sec_libs: "Erkannte Upscaler- & Frame-Gen-Bibliotheken",
    gfx_reset_auto: "Auf Automatik zurücksetzen",
    gfx_reload: "Neu laden",
    gfx_save_ini: "settings.ini speichern",

    saves_title: "Spielstände, Einstellungen & Backups",
    saves_subtitle: "Übernehme Daten aus anderen Installationen oder bereinige fremde Einträge mit Backup.",
    saves_sec_import: "Spielstände & Einstellungen importieren",
    saves_import_desc: "Übernimm Spielstände, settings.ini und controls.ini aus einer anderen Legend- oder larp-Installation. Die Quelle wird nur gelesen; alles Ersetzte wird vorher gesichert.",
    saves_import_btn: "Aus anderer Installation importieren...",
    saves_open_backups: "Backups öffnen",
    saves_open_data: "Datenordner öffnen",
    saves_sec_health: "Prüfung der settings.ini",
    saves_health_ok: "Deine settings.ini ist sauber — keine fremden oder riskanten Einträge gefunden.",
    saves_health_warn: "Fremde oder riskante Einträge in settings.ini gefunden. Sicher mit Backup bereinigen.",
    saves_clean_btn: "Bereinigen (mit Backup)...",
    saves_ignore_btn: "Ignorieren",

    sys_title: "System & Cache",
    sys_subtitle: "Speicherpfade, automatischer Absturzschutz sowie Shader- und Pipeline-Cache.",
    sys_sec_paths: "Speicher- & Laufzeitpfade",
    sys_sec_guard: "Automatischer Stabilitätsschutz",
    sys_sec_cache: "Shader- & Pipeline-Cache",
    sys_choose_cache: "Cache-Ordner wählen...",
    sys_reset_default: "Standard",
    sys_open_cache: "Cache öffnen",
    sys_clear_shaders: "Shader leeren",
    sys_clear_pipelines: "Pipelines leeren",
    sys_fix_nv_heap: "NVIDIA Shader-Heap anheben (2048 MiB)",
    heap_required: "NVIDIA-Profil vor dem Start prüfen",
    heap_prompt: "Ein kleiner NVIDIA-Shader-Heap kann nach einem Treiberupdate Abstürze begünstigen. Dieses Treiberprofil dauerhaft auf 2048 MiB setzen? Das gilt auch für weitere Anwendungen im selben Profil. Windows fragt ggf. nach Administratorrechten.",
    heap_blocked: "Start gestoppt. NVIDIA-Profil konnte nicht bestätigt werden. Bitte prüfen und erneut versuchen.",
    heap_cancelled: "NVIDIA-Reparatur abgebrochen. Spielstart gestoppt.",
    heap_verified: "NVIDIA-Shader-Heap mit mindestens 2048 MiB bestätigt.",
    sys_rescan_btn: "System neu prüfen",

    logs_title: "Protokolle, Updates & Credits",
    logs_subtitle: "Diagnose-Pakete, SHA-256-geprüfte GitHub-Updates und Open-Source-Grundlagen.",
    logs_sec_diag: "Diagnose-Protokolle",
    logs_package_btn: "Logs packen (ZIP)",
    logs_packaging_btn: "Packe Logs...",
    logs_open_btn: "Log-Ordner öffnen",
    logs_sec_updates: "Geprüfte GitHub-Updates",
    logs_check_now: "Jetzt prüfen",
    logs_check_startup: "Beim Start nach Updates suchen",
    logs_sec_credits: "Credits & GPL-3.0-or-later Lizenz",
    logs_download_install: "Herunterladen & Installieren",
    logs_open_github: "Auf GitHub öffnen",
};

const ES: Strings = Strings {
    nav_play: "Jugar",
    nav_graphics: "Gráficos",
    nav_saves: "Partidas",
    nav_system: "Sistema",
    nav_logs_updates: "Registros y Updates",
    sidebar_by_fac: "FIDELITY FIRST · FAC",
    sidebar_join_fluxer: "Unirse a Fluxer",
    sidebar_fluxer_sub: "Comunidad FAC",
    sidebar_updates: "Actualizar",
    sidebar_language: "Idioma",

    btn_play: "Jugar",
    btn_save: "Guardar",
    status_finish_setup: "Completa la configuración para jugar",
    status_ready_prefix: "Listo",
    quick_preview_c64: "Vista previa intro C64",
    quick_c64_open: "Intro C64 abierta...",
    quick_rescan: "Reescanear hardware",
    quick_open_data: "Abrir carpeta de datos",
    quick_open_logs: "Abrir registros",
    probe_checking: "Comprobando el hardware…",
    probe_failed: "La comprobación del hardware terminó sin resultado. Vuelve a escanear para intentarlo de nuevo.",

    setup_title: "Configurar Legend",
    setup_subtitle: "Legend detecta casi todo automáticamente.",
    setup_step1_title: "Elige el ejecutable del juego",
    setup_step1_desc: "Selecciona game_scarlett_master.exe — Legend nunca modifica la carpeta del juego.",
    setup_step1_btn: "Elegir archivo...",
    setup_step2_title: "Legend Core encontrado",
    setup_step3_title: "Importar partidas y ajustes",
    setup_step3_desc: "Opcional — copia tus partidas de otra instalación de Legend o larp de forma segura.",
    setup_step3_btn: "Importar...",
    setup_step4_title: "Elige preset y prepara shaders",
    setup_step4_desc: "El perfil recomendado se ajusta a tu PC.",
    setup_nv_note: "Perfil de memoria de shaders NVIDIA — revísalo en \"Sistema\" para evitar cierres.",
    setup_check_btn: "Revisar",

    play_title: "Jugar a Legend",
    play_subtitle: "Elige el preset ideal para ti o inicia directamente con tu configuración.",
    play_game_verified: "Carpeta del juego verificada (solo lectura)",
    play_change_btn: "Cambiar...",
    presets_heading: "Presets",
    presets_hint: "Pulsa ? en cualquier preset para ver sus ventajas en lenguaje sencillo.",
    btn_apply: "Aplicar",
    badge_active: "Activo",
    help_tooltip: "¿Qué ventajas tiene?",
    help_modal_heading: "¿Por qué elegir este preset?",
    help_modal_apply: "Usar este preset",
    btn_close: "Cerrar",
    summary_heading: "Configuración activa",

    gfx_title: "Gráficos y Audio",
    gfx_subtitle: "Los cambios se guardan solos y están protegidos por el Guardián de Estabilidad.",
    gfx_sec_display: "Pantalla y Reescalado",
    gfx_sec_pacing: "Fotogramas, Reflex y Generación de Cuadros",
    gfx_sec_quality: "Calidad, Cámara, HUD y Audio",
    gfx_sec_libs: "Bibliotecas de Reescalado detectadas",
    gfx_reset_auto: "Restablecer modo automático",
    gfx_reload: "Recargar",
    gfx_save_ini: "Guardar settings.ini",

    saves_title: "Partidas, Ajustes y Copias",
    saves_subtitle: "Importa desde otra instalación o limpia ajustes externos con copia de seguridad.",
    saves_sec_import: "Importar partidas y ajustes",
    saves_import_desc: "Trae partidas, settings.ini y controls.ini desde otra instalación de Legend o larp. El origen solo se lee y todo lo reemplazado se respalda antes.",
    saves_import_btn: "Importar de otra instalación...",
    saves_open_backups: "Abrir copias",
    saves_open_data: "Abrir carpeta de datos",
    saves_sec_health: "Revisión de settings.ini",
    saves_health_ok: "Tu settings.ini está limpio — sin claves ajenas ni ajustes arriesgados.",
    saves_health_warn: "Se detectaron ajustes externos o arriesgados en settings.ini. Limpia con copia de seguridad.",
    saves_clean_btn: "Limpiar (con copia)...",
    saves_ignore_btn: "Ignorar",

    sys_title: "Sistema y Caché",
    sys_subtitle: "Rutas de almacenamiento, protección automática y herramientas de caché.",
    sys_sec_paths: "Rutas de almacenamiento",
    sys_sec_guard: "Protección automática",
    sys_sec_cache: "Caché de Shaders y Pipelines",
    sys_choose_cache: "Elegir carpeta de caché...",
    sys_reset_default: "Por defecto",
    sys_open_cache: "Abrir caché",
    sys_clear_shaders: "Limpiar Shaders",
    sys_clear_pipelines: "Limpiar Pipelines",
    sys_fix_nv_heap: "Ajustar Heap NVIDIA (2048 MiB)",
    heap_required: "Revisar el perfil NVIDIA antes de jugar",
    heap_prompt: "Un heap de shaders pequeño puede causar fallos tras actualizar el controlador NVIDIA. ¿Fijar 2048 MiB de forma permanente en este perfil? Afecta a las demás aplicaciones del mismo perfil. Windows puede pedir permiso.",
    heap_blocked: "Inicio detenido. No se pudo verificar el perfil NVIDIA. Revísalo y vuelve a intentarlo.",
    heap_cancelled: "Reparación cancelada. El juego no se inició.",
    heap_verified: "Heap NVIDIA verificado con al menos 2048 MiB.",
    sys_rescan_btn: "Reescanear sistema",

    logs_title: "Registros, Updates y Créditos",
    logs_subtitle: "Paquetes de diagnóstico, actualizaciones verificadas por SHA-256 y licencias.",
    logs_sec_diag: "Registros de diagnóstico",
    logs_package_btn: "Empaquetar Logs (ZIP)",
    logs_packaging_btn: "Empaquetando...",
    logs_open_btn: "Abrir carpeta de logs",
    logs_sec_updates: "Actualizaciones verificadas de GitHub",
    logs_check_now: "Comprobar ahora",
    logs_check_startup: "Buscar actualizaciones al iniciar",
    logs_sec_credits: "Créditos y Licencia GPL-3.0-or-later",
    logs_download_install: "Descargar e instalar",
    logs_open_github: "Abrir en GitHub",
};

const FR: Strings = Strings {
    nav_play: "Jouer",
    nav_graphics: "Graphismes",
    nav_saves: "Sauvegardes",
    nav_system: "Système",
    nav_logs_updates: "Journaux & MàJ",
    sidebar_by_fac: "FIDELITY FIRST · FAC",
    sidebar_join_fluxer: "Rejoindre Fluxer",
    sidebar_fluxer_sub: "Communauté FAC",
    sidebar_updates: "Mises à jour",
    sidebar_language: "Langue",

    btn_play: "Jouer",
    btn_save: "Enregistrer",
    status_finish_setup: "Terminez la configuration pour jouer",
    status_ready_prefix: "Prêt",
    quick_preview_c64: "Aperçu intro C64",
    quick_c64_open: "Intro C64 ouverte...",
    quick_rescan: "Réanalyser le matériel",
    quick_open_data: "Ouvrir dossier Data",
    quick_open_logs: "Ouvrir journaux",
    probe_checking: "Vérification du matériel…",
    probe_failed: "La vérification du matériel s'est terminée sans résultat. Relancez l'analyse pour réessayer.",

    setup_title: "Configurer Legend",
    setup_subtitle: "Legend détecte presque tout automatiquement.",
    setup_step1_title: "Sélectionnez l'exécutable du jeu",
    setup_step1_desc: "Choisissez game_scarlett_master.exe — le dossier du jeu reste strictement intact.",
    setup_step1_btn: "Choisir fichier...",
    setup_step2_title: "Legend Core détecté",
    setup_step3_title: "Importer sauvegardes & réglages",
    setup_step3_desc: "Optionnel — copiez vos sauvegardes depuis une autre installation Legend ou larp.",
    setup_step3_btn: "Importer...",
    setup_step4_title: "Choisir un profil & préparer shaders",
    setup_step4_desc: "Le profil recommandé est adapté à votre PC.",
    setup_nv_note: "Profil shader NVIDIA — à vérifier dans « Système » pour éviter tout crash.",
    setup_check_btn: "Vérifier",

    play_title: "Jouer à Legend",
    play_subtitle: "Choisissez un profil adapté ou lancez directement votre configuration.",
    play_game_verified: "Dossier du jeu vérifié (lecture seule)",
    play_change_btn: "Modifier...",
    presets_heading: "Profils",
    presets_hint: "Cliquez sur ? sur un profil pour voir ses avantages simplement.",
    btn_apply: "Appliquer",
    badge_active: "Actif",
    help_tooltip: "Quels sont les avantages ?",
    help_modal_heading: "Pourquoi choisir ce profil ?",
    help_modal_apply: "Utiliser ce profil",
    btn_close: "Fermer",
    summary_heading: "Configuration active",

    gfx_title: "Graphismes & Audio",
    gfx_subtitle: "Les changements sont sauvegardés automatiquement avec protection de stabilité.",
    gfx_sec_display: "Affichage & Upscaling",
    gfx_sec_pacing: "Fluidité, Reflex & Frame Generation",
    gfx_sec_quality: "Qualité, Caméra, ATH & Audio",
    gfx_sec_libs: "Bibliothèques Upscaler détectées",
    gfx_reset_auto: "Rétablir le mode auto",
    gfx_reload: "Recharger",
    gfx_save_ini: "Enregistrer settings.ini",

    saves_title: "Sauvegardes, Réglages & Backups",
    saves_subtitle: "Importez depuis une autre installation ou nettoyez settings.ini avec sauvegarde.",
    saves_sec_import: "Importer sauvegardes et réglages",
    saves_import_desc: "Importez vos sauvegardes, settings.ini et controls.ini depuis une autre installation Legend ou larp. La source est uniquement lue et chaque fichier remplacé est sauvegardé.",
    saves_import_btn: "Importer d'une autre installation...",
    saves_open_backups: "Ouvrir backups",
    saves_open_data: "Ouvrir dossier Data",
    saves_sec_health: "Contrôle de settings.ini",
    saves_health_ok: "Votre settings.ini est propre — aucune clé étrangère ni option risquée détectée.",
    saves_health_warn: "Options étrangères ou risquées détectées dans settings.ini. Nettoyage sûr recommandé.",
    saves_clean_btn: "Nettoyer (avec backup)...",
    saves_ignore_btn: "Ignorer",

    sys_title: "Système & Cache",
    sys_subtitle: "Chemins de stockage, protections automatiques et gestion du cache.",
    sys_sec_paths: "Chemins de stockage",
    sys_sec_guard: "Protection automatique",
    sys_sec_cache: "Cache Shaders & Pipelines",
    sys_choose_cache: "Choisir dossier cache...",
    sys_reset_default: "Par défaut",
    sys_open_cache: "Ouvrir cache",
    sys_clear_shaders: "Vider Shaders",
    sys_clear_pipelines: "Vider Pipelines",
    sys_fix_nv_heap: "Corriger Heap NVIDIA (2048 Mio)",
    heap_required: "Vérifier le profil NVIDIA avant de jouer",
    heap_prompt: "Un petit tas de shaders peut provoquer des plantages après une mise à jour du pilote NVIDIA. Régler ce profil sur 2048 Mio de façon permanente ? Les autres applications du même profil sont aussi concernées. Windows peut demander votre autorisation.",
    heap_blocked: "Lancement interrompu. Vérification du profil NVIDIA impossible. Vérifiez le profil et réessayez.",
    heap_cancelled: "Réparation annulée. Le jeu reste fermé.",
    heap_verified: "Tas de shaders NVIDIA vérifié à 2048 Mio ou plus.",
    sys_rescan_btn: "Réanalyser le système",

    logs_title: "Journaux, Mises à jour & Crédits",
    logs_subtitle: "Archives de diagnostic, mises à jour vérifiées SHA-256 et licences open-source.",
    logs_sec_diag: "Journaux de diagnostic",
    logs_package_btn: "Compresser Logs (ZIP)",
    logs_packaging_btn: "Compression...",
    logs_open_btn: "Ouvrir dossier logs",
    logs_sec_updates: "Mises à jour GitHub vérifiées",
    logs_check_now: "Vérifier",
    logs_check_startup: "Vérifier les mises à jour au démarrage",
    logs_sec_credits: "Crédits & Licence GPL-3.0-or-later",
    logs_download_install: "Télécharger & Installer",
    logs_open_github: "Ouvrir sur GitHub",
};

const PT: Strings = Strings {
    nav_play: "Jogar",
    nav_graphics: "Gráficos",
    nav_saves: "Saves e Importar",
    nav_system: "Sistema",
    nav_logs_updates: "Logs e Updates",
    sidebar_by_fac: "FIDELITY FIRST · FAC",
    sidebar_join_fluxer: "Entrar no Fluxer",
    sidebar_fluxer_sub: "Comunidade FAC",
    sidebar_updates: "Atualizações",
    sidebar_language: "Idioma",

    btn_play: "Jogar",
    btn_save: "Salvar",
    status_finish_setup: "Conclua a configuração para jogar",
    status_ready_prefix: "Pronto",
    quick_preview_c64: "Prévia da intro C64",
    quick_c64_open: "Intro C64 aberta...",
    quick_rescan: "Reescanear hardware",
    quick_open_data: "Abrir pasta Data",
    quick_open_logs: "Abrir pasta Logs",
    probe_checking: "Verificando o hardware…",
    probe_failed: "A verificação do hardware terminou sem resultado. Reescaneie para tentar de novo.",

    setup_title: "Configurar Legend",
    setup_subtitle: "O Legend detecta quase tudo automaticamente.",
    setup_step1_title: "Selecione o executável do jogo",
    setup_step1_desc: "Escolha game_scarlett_master.exe — a pasta do jogo é tratada como somente leitura.",
    setup_step1_btn: "Escolher arquivo...",
    setup_step2_title: "Legend Core encontrado",
    setup_step3_title: "Importar saves e ajustes",
    setup_step3_desc: "Opcional — copie seus saves com segurança de outra instalação Legend ou larp.",
    setup_step3_btn: "Importar...",
    setup_step4_title: "Escolha um preset e prepare shaders",
    setup_step4_desc: "O perfil recomendado é ajustado ao seu PC.",
    setup_nv_note: "Perfil de shader NVIDIA — verifique em \"Sistema\" para evitar travamentos.",
    setup_check_btn: "Verificar",

    play_title: "Jogar Legend",
    play_subtitle: "Escolha o preset ideal ou inicie diretamente com sua configuração atual.",
    play_game_verified: "Pasta do jogo verificada (somente leitura)",
    play_change_btn: "Alterar...",
    presets_heading: "Presets",
    presets_hint: "Clique em ? em qualquer preset para ver as vantagens sem termos técnicos.",
    btn_apply: "Aplicar",
    badge_active: "Ativo",
    help_tooltip: "Quais são as vantagens?",
    help_modal_heading: "Por que escolher este preset?",
    help_modal_apply: "Usar este preset",
    btn_close: "Fechar",
    summary_heading: "Configuração ativa",

    gfx_title: "Gráficos e Áudio",
    gfx_subtitle: "Alterações são salvas automaticamente e protegidas pelo Guarda de Estabilidade.",
    gfx_sec_display: "Tela e Upscaling",
    gfx_sec_pacing: "Ritmo de Quadros, Reflex e Frame Generation",
    gfx_sec_quality: "Qualidade, Câmera, HUD e Áudio",
    gfx_sec_libs: "Bibliotecas de Upscaler detectadas",
    gfx_reset_auto: "Restaurar modo automático",
    gfx_reload: "Recarregar",
    gfx_save_ini: "Salvar settings.ini",

    saves_title: "Saves, Ajustes e Backups",
    saves_subtitle: "Importe de outra instalação ou limpe chaves externas com backup verificado.",
    saves_sec_import: "Importar saves e ajustes",
    saves_import_desc: "Traga saves, settings.ini e controls.ini de outra instalação Legend ou larp. A origem é apenas lida e tudo que for substituído recebe backup antes.",
    saves_import_btn: "Importar de outra instalação...",
    saves_open_backups: "Abrir backups",
    saves_open_data: "Abrir pasta Data",
    saves_sec_health: "Saúde do settings.ini",
    saves_health_ok: "Seu settings.ini está limpo — nenhuma chave externa ou opção arriscada.",
    saves_health_warn: "Opções externas ou arriscadas encontradas no settings.ini. Limpe com backup.",
    saves_clean_btn: "Limpar (com backup)...",
    saves_ignore_btn: "Ignorar",

    sys_title: "Sistema e Cache",
    sys_subtitle: "Caminhos de armazenamento, proteção automática e gerenciamento de cache.",
    sys_sec_paths: "Caminhos de armazenamento",
    sys_sec_guard: "Proteção automática",
    sys_sec_cache: "Cache de Shaders e Pipelines",
    sys_choose_cache: "Escolher pasta de cache...",
    sys_reset_default: "Padrão",
    sys_open_cache: "Abrir cache",
    sys_clear_shaders: "Limpar Shaders",
    sys_clear_pipelines: "Limpar Pipelines",
    sys_fix_nv_heap: "Corrigir Heap NVIDIA (2048 MiB)",
    heap_required: "Verificar o perfil NVIDIA antes de jogar",
    heap_prompt: "Um heap de shaders pequeno pode causar falhas após atualizar o driver NVIDIA. Definir 2048 MiB de forma permanente neste perfil? Isso afeta os outros aplicativos do mesmo perfil. O Windows pode pedir permissão.",
    heap_blocked: "Início interrompido. Não foi possível confirmar o perfil NVIDIA. Verifique e tente novamente.",
    heap_cancelled: "Reparo cancelado. O jogo não foi iniciado.",
    heap_verified: "Heap NVIDIA verificado com pelo menos 2048 MiB.",
    sys_rescan_btn: "Reescanear sistema",

    logs_title: "Logs, Atualizações e Créditos",
    logs_subtitle: "Pacotes de diagnóstico, atualizações verificadas SHA-256 e créditos open-source.",
    logs_sec_diag: "Logs de diagnóstico",
    logs_package_btn: "Empacotar Logs (ZIP)",
    logs_packaging_btn: "Empacotando...",
    logs_open_btn: "Abrir pasta de logs",
    logs_sec_updates: "Atualizações verificadas no GitHub",
    logs_check_now: "Verificar agora",
    logs_check_startup: "Buscar atualizações ao iniciar",
    logs_sec_credits: "Créditos e Licença GPL-3.0-or-later",
    logs_download_install: "Baixar e Instalar",
    logs_open_github: "Abrir no GitHub",
};

const PL: Strings = Strings {
    nav_play: "Graj",
    nav_graphics: "Grafika",
    nav_saves: "Zapisy i Import",
    nav_system: "System",
    nav_logs_updates: "Logi i Aktualizacje",
    sidebar_by_fac: "FIDELITY FIRST · FAC",
    sidebar_join_fluxer: "Dołącz do Fluxer",
    sidebar_fluxer_sub: "Społeczność FAC",
    sidebar_updates: "Aktualizacje",
    sidebar_language: "Język",

    btn_play: "Graj",
    btn_save: "Zapisz",
    status_finish_setup: "Dokończ konfigurację, aby zagrać",
    status_ready_prefix: "Gotowy",
    quick_preview_c64: "Podgląd intra C64",
    quick_c64_open: "Intro C64 otwarte...",
    quick_rescan: "Skanuj sprzęt ponownie",
    quick_open_data: "Otwórz folder Data",
    quick_open_logs: "Otwórz folder Logs",
    probe_checking: "Sprawdzanie sprzętu…",
    probe_failed: "Sprawdzanie sprzętu zakończyło się bez wyniku. Skanuj ponownie, aby spróbować jeszcze raz.",

    setup_title: "Konfiguracja Legend",
    setup_subtitle: "Legend wykrywa prawie wszystko automatycznie.",
    setup_step1_title: "Wybierz plik wykonywalny gry",
    setup_step1_desc: "Wskaż game_scarlett_master.exe — Legend traktuje folder gry wyłącznie do odczytu.",
    setup_step1_btn: "Wybierz plik...",
    setup_step2_title: "Znaleziono Legend Core",
    setup_step3_title: "Importuj zapisy i ustawienia",
    setup_step3_desc: "Opcjonalnie — bezpiecznie skopiuj zapisy z innej instalacji Legend lub larp.",
    setup_step3_btn: "Importuj...",
    setup_step4_title: "Wybierz profil i przygotuj shadery",
    setup_step4_desc: "Zalecany profil jest dopasowany do Twojego komputera.",
    setup_nv_note: "Profil shaderów NVIDIA — sprawdź w „System”, aby zapobiec awariom.",
    setup_check_btn: "Sprawdź",

    play_title: "Graj w Legend",
    play_subtitle: "Wybierz profil dopasowany do stylu gry lub uruchom od razu.",
    play_game_verified: "Folder gry zweryfikowany (tylko do odczytu)",
    play_change_btn: "Zmień...",
    presets_heading: "Profile",
    presets_hint: "Kliknij ? przy profilu, aby poznać jego zalety bez technicznego żargonu.",
    btn_apply: "Zastosuj",
    badge_active: "Aktywny",
    help_tooltip: "Jakie są zalety?",
    help_modal_heading: "Dlaczego warto wybrać ten profil?",
    help_modal_apply: "Użyj tego profilu",
    btn_close: "Zamknij",
    summary_heading: "Aktywna konfiguracja",

    gfx_title: "Grafika i Dźwięk",
    gfx_subtitle: "Zmiany zapisują się automatycznie pod opieką Ochrony Stabilności.",
    gfx_sec_display: "Ekran i Skalowanie",
    gfx_sec_pacing: "Płynność, Reflex i Frame Generation",
    gfx_sec_quality: "Jakość, Kamera, HUD i Dźwięk",
    gfx_sec_libs: "Wykryte biblioteki Upscaler / FG",
    gfx_reset_auto: "Przywróć tryb automatyczny",
    gfx_reload: "Wczytaj z dysku",
    gfx_save_ini: "Zapisz settings.ini",

    saves_title: "Zapisy, Ustawienia i Kopie",
    saves_subtitle: "Importuj z innej instalacji lub wyczyść obce wpisy z pełną kopią zapasową.",
    saves_sec_import: "Importuj zapisy i ustawienia",
    saves_import_desc: "Przenieś zapisy gry, settings.ini i controls.ini z innej instalacji Legend lub larp. Źródło jest tylko czytane, a zastępowane pliki najpierw trafiają do kopii zapasowej.",
    saves_import_btn: "Importuj z innej instalacji...",
    saves_open_backups: "Otwórz kopie",
    saves_open_data: "Otwórz folder Data",
    saves_sec_health: "Kontrola settings.ini",
    saves_health_ok: "Twój plik settings.ini jest czysty — brak obcych i ryzykownych wpisów.",
    saves_health_warn: "Wykryto obce lub ryzykowne wpisy w settings.ini. Zalecane czyszczenie z kopią.",
    saves_clean_btn: "Wyczyść (z kopią)...",
    saves_ignore_btn: "Ignoruj",

    sys_title: "System i Pamięć Podręczna",
    sys_subtitle: "Ścieżki danych, automatyczna ochrona stabilności i zarządzanie pamięcią shaderów.",
    sys_sec_paths: "Ścieżki danych i środowiska",
    sys_sec_guard: "Automatyczna Ochrona Stabilności",
    sys_sec_cache: "Pamięć Shaderów i Pipeline",
    sys_choose_cache: "Wybierz folder cache...",
    sys_reset_default: "Domyślny",
    sys_open_cache: "Otwórz cache",
    sys_clear_shaders: "Wyczyść Shadery",
    sys_clear_pipelines: "Wyczyść Pipeline",
    sys_fix_nv_heap: "Zwiększ Heap NVIDIA (2048 MiB)",
    heap_required: "Sprawdź profil NVIDIA przed grą",
    heap_prompt: "Mała sterta shaderów może powodować awarie po aktualizacji sterownika NVIDIA. Ustawić na stałe 2048 MiB w tym profilu? Zmiana dotyczy też innych aplikacji w tym samym profilu. Windows może poprosić o zgodę.",
    heap_blocked: "Start zatrzymany. Nie udało się potwierdzić profilu NVIDIA. Sprawdź go i spróbuj ponownie.",
    heap_cancelled: "Anulowano naprawę. Gra nie została uruchomiona.",
    heap_verified: "Potwierdzono co najmniej 2048 MiB dla sterty shaderów NVIDIA.",
    sys_rescan_btn: "Skanuj system ponownie",

    logs_title: "Logi, Aktualizacje i Autorzy",
    logs_subtitle: "Pakiety diagnostyczne, aktualizacje z weryfikacją SHA-256 i licencje open-source.",
    logs_sec_diag: "Logi diagnostyczne",
    logs_package_btn: "Spakuj Logi (ZIP)",
    logs_packaging_btn: "Pakowanie...",
    logs_open_btn: "Otwórz folder logów",
    logs_sec_updates: "Zweryfikowane aktualizacje GitHub",
    logs_check_now: "Sprawdź teraz",
    logs_check_startup: "Sprawdzaj aktualizacje przy starcie",
    logs_sec_credits: "Autorzy i Licencja GPL-3.0-or-later",
    logs_download_install: "Pobierz i Zainstaluj",
    logs_open_github: "Otwórz na GitHub",
};

/// Localized copy for the OptiScaler card (Graphics page) and Play pill.
#[derive(Debug, Clone, Copy)]
pub struct OptiStrings {
    pub tab_settings: &'static str,
    pub tab_upscalers: &'static str,
    pub state_active: &'static str,
    pub state_parked: &'static str,
    pub state_absent: &'static str,
    pub variant_nr: &'static str,
    pub turn_off: &'static str,
    pub turn_on: &'static str,
    pub folder: &'static str,
    pub rescan: &'static str,
    pub optifg_on: &'static str,
    pub optifg_off: &'static str,
    pub nr_label: &'static str,
    pub nr_needs_fork: &'static str,
    pub nr_not_nvidia: &'static str,
    pub nr_driver_old: &'static str,
    pub nr_no_runtime: &'static str,
    pub nr_next_start: &'static str,
    pub conf_d3d12: &'static str,
    pub conf_misplaced: &'static str,
    /// Followed by `: ` and the names of the DLLs.
    pub conf_several: &'static str,
    pub conf_several_tip: &'static str,
    /// OptiScaler is active as `version.dll`.
    pub warn_version_dll: &'static str,
    pub conf_nr_runtime: &'static str,
    pub fix: &'static str,
    pub links_heading: &'static str,
    pub third_party: &'static str,
    pub third_party_tip: &'static str,
    pub install_hint: &'static str,
}

pub const fn opti_strings(lang: UiLang) -> &'static OptiStrings {
    match lang {
        UiLang::En => &OPTI_EN,
        UiLang::De => &OPTI_DE,
        UiLang::Es => &OPTI_ES,
        UiLang::Fr => &OPTI_FR,
        UiLang::Pt => &OPTI_PT,
        UiLang::Pl => &OPTI_PL,
    }
}

const OPTI_EN: OptiStrings = OptiStrings {
    tab_settings: "Settings",
    tab_upscalers: "Upscalers & OptiScaler",
    state_active: "Active",
    state_parked: "Off",
    state_absent: "Not installed",
    variant_nr: "Neural Rendering build",
    turn_off: "Turn off",
    turn_on: "Turn on",
    folder: "Folder",
    rescan: "Rescan",
    optifg_on: "OptiFG on · Legend frame generation off",
    optifg_off: "OptiFG off",
    nr_label: "DLSS 5 Neural Rendering",
    nr_needs_fork: "needs the dlss-unlocked OptiScaler build",
    nr_not_nvidia: "needs an NVIDIA RTX GPU",
    nr_driver_old: "needs NVIDIA driver 610.88+ (616.64+ recommended) · installed",
    nr_no_runtime: "nvngx_dlssnr.dll missing next to Legend-FAC.exe",
    nr_next_start: "applies on next game start",
    conf_d3d12: "Foreign D3D12Core.dll next to Legend-FAC.exe clashes with Legend's Agility SDK",
    conf_misplaced: "OptiScaler files in a folder where they do not load",
    conf_several: "Several OptiScaler DLLs are active, only one may be",
    conf_several_tip: "Turn off parks them all, turn on brings one back.",
    warn_version_dll: "OptiScaler as version.dll can crash the game at start (stack overflow). Turn it off, or use another of its file names. No name is guaranteed to work on every PC.",
    conf_nr_runtime: "Neural Rendering file has the wrong name or folder (must be nvngx_dlssnr.dll next to Legend-FAC.exe)",
    fix: "Fix",
    links_heading: "Recommended for your GPU",
    third_party: "3rd-party",
    third_party_tip: "Third-party mod · not reviewed by Legend · use at your own risk · not included in Legend downloads",
    install_hint: "Download, extract next to Legend-FAC.exe, then press Rescan.",
};

const OPTI_DE: OptiStrings = OptiStrings {
    tab_settings: "Einstellungen",
    tab_upscalers: "Upscaler & OptiScaler",
    state_active: "Aktiv",
    state_parked: "Aus",
    state_absent: "Nicht installiert",
    variant_nr: "Neural-Rendering-Build",
    turn_off: "Ausschalten",
    turn_on: "Einschalten",
    folder: "Ordner",
    rescan: "Neu prüfen",
    optifg_on: "OptiFG an · Legend Frame Generation aus",
    optifg_off: "OptiFG aus",
    nr_label: "DLSS 5 Neural Rendering",
    nr_needs_fork: "braucht den OptiScaler-Build von dlss-unlocked",
    nr_not_nvidia: "braucht eine NVIDIA-RTX-Grafikkarte",
    nr_driver_old: "braucht NVIDIA-Treiber 610.88+ (empfohlen 616.64+) · installiert",
    nr_no_runtime: "nvngx_dlssnr.dll fehlt neben Legend-FAC.exe",
    nr_next_start: "gilt ab dem nächsten Spielstart",
    conf_d3d12: "Fremde D3D12Core.dll neben Legend-FAC.exe beißt sich mit Legends Agility SDK",
    conf_misplaced: "OptiScaler-Dateien in einem Ordner, in dem sie nicht greifen",
    conf_several: "Mehrere OptiScaler-DLLs sind aktiv, erlaubt ist nur eine",
    conf_several_tip: "Ausschalten legt alle still, Einschalten holt eine zurück.",
    warn_version_dll: "OptiScaler als version.dll kann das Spiel beim Start abstürzen lassen (Stack-Überlauf). Schalte es aus oder nutze einen anderen seiner Dateinamen. Kein Name läuft garantiert auf jedem PC.",
    conf_nr_runtime: "Neural-Rendering-Datei falsch benannt oder im falschen Ordner (muss nvngx_dlssnr.dll neben Legend-FAC.exe sein)",
    fix: "Beheben",
    links_heading: "Empfohlen für deine Grafikkarte",
    third_party: "Drittanbieter",
    third_party_tip: "Drittanbieter-Mod · nicht von Legend geprüft · auf eigene Gefahr · nicht in Legend-Downloads enthalten",
    install_hint: "Herunterladen, neben Legend-FAC.exe entpacken, dann Neu prüfen.",
};

const OPTI_ES: OptiStrings = OptiStrings {
    tab_settings: "Ajustes",
    tab_upscalers: "Reescaladores y OptiScaler",
    state_active: "Activo",
    state_parked: "Apagado",
    state_absent: "No instalado",
    variant_nr: "Versión Neural Rendering",
    turn_off: "Apagar",
    turn_on: "Encender",
    folder: "Carpeta",
    rescan: "Reescanear",
    optifg_on: "OptiFG activo · generación de cuadros de Legend apagada",
    optifg_off: "OptiFG apagado",
    nr_label: "DLSS 5 Neural Rendering",
    nr_needs_fork: "requiere la versión de OptiScaler de dlss-unlocked",
    nr_not_nvidia: "requiere una GPU NVIDIA RTX",
    nr_driver_old: "requiere driver NVIDIA 610.88+ (recomendado 616.64+) · instalado",
    nr_no_runtime: "falta nvngx_dlssnr.dll junto a Legend-FAC.exe",
    nr_next_start: "se aplica al iniciar el juego",
    conf_d3d12: "Un D3D12Core.dll ajeno junto a Legend-FAC.exe choca con el Agility SDK de Legend",
    conf_misplaced: "Archivos de OptiScaler en una carpeta donde no se cargan",
    conf_several: "Hay varias DLL de OptiScaler activas y solo puede haber una",
    conf_several_tip: "Apagar las desactiva todas; encender recupera una.",
    warn_version_dll: "OptiScaler como version.dll puede cerrar el juego al iniciar (desbordamiento de pila). Apágalo o usa otro de sus nombres de archivo. Ningún nombre garantiza que funcione en todos los PC.",
    conf_nr_runtime: "El archivo de Neural Rendering tiene nombre o carpeta incorrectos (debe ser nvngx_dlssnr.dll junto a Legend-FAC.exe)",
    fix: "Arreglar",
    links_heading: "Recomendado para tu GPU",
    third_party: "Terceros",
    third_party_tip: "Mod de terceros · no revisado por Legend · bajo tu propio riesgo · no incluido en las descargas de Legend",
    install_hint: "Descarga, extrae junto a Legend-FAC.exe y pulsa Reescanear.",
};

const OPTI_FR: OptiStrings = OptiStrings {
    tab_settings: "Réglages",
    tab_upscalers: "Upscalers & OptiScaler",
    state_active: "Actif",
    state_parked: "Désactivé",
    state_absent: "Non installé",
    variant_nr: "Version Neural Rendering",
    turn_off: "Désactiver",
    turn_on: "Activer",
    folder: "Dossier",
    rescan: "Réanalyser",
    optifg_on: "OptiFG actif · génération d'images Legend désactivée",
    optifg_off: "OptiFG désactivé",
    nr_label: "DLSS 5 Neural Rendering",
    nr_needs_fork: "nécessite la version OptiScaler de dlss-unlocked",
    nr_not_nvidia: "nécessite un GPU NVIDIA RTX",
    nr_driver_old: "nécessite le pilote NVIDIA 610.88+ (616.64+ conseillé) · installé",
    nr_no_runtime: "nvngx_dlssnr.dll absent à côté de Legend-FAC.exe",
    nr_next_start: "appliqué au prochain lancement",
    conf_d3d12: "Un D3D12Core.dll étranger à côté de Legend-FAC.exe entre en conflit avec l'Agility SDK de Legend",
    conf_misplaced: "Fichiers OptiScaler dans un dossier où ils ne se chargent pas",
    conf_several: "Plusieurs DLL OptiScaler sont actives, une seule est permise",
    conf_several_tip: "Désactiver les met toutes de côté, activer en remet une.",
    warn_version_dll: "OptiScaler sous le nom version.dll peut faire planter le jeu au démarrage (dépassement de pile). Désactivez-le ou utilisez un autre de ses noms de fichier. Aucun nom n'est garanti sur tous les PC.",
    conf_nr_runtime: "Le fichier Neural Rendering a un mauvais nom ou dossier (doit être nvngx_dlssnr.dll à côté de Legend-FAC.exe)",
    fix: "Corriger",
    links_heading: "Recommandé pour votre GPU",
    third_party: "Tiers",
    third_party_tip: "Mod tiers · non vérifié par Legend · à vos risques · non inclus dans les téléchargements Legend",
    install_hint: "Téléchargez, extrayez à côté de Legend-FAC.exe, puis Réanalyser.",
};

const OPTI_PT: OptiStrings = OptiStrings {
    tab_settings: "Ajustes",
    tab_upscalers: "Upscalers e OptiScaler",
    state_active: "Ativo",
    state_parked: "Desligado",
    state_absent: "Não instalado",
    variant_nr: "Versão Neural Rendering",
    turn_off: "Desligar",
    turn_on: "Ligar",
    folder: "Pasta",
    rescan: "Reescanear",
    optifg_on: "OptiFG ligado · geração de quadros do Legend desligada",
    optifg_off: "OptiFG desligado",
    nr_label: "DLSS 5 Neural Rendering",
    nr_needs_fork: "requer a versão do OptiScaler do dlss-unlocked",
    nr_not_nvidia: "requer uma GPU NVIDIA RTX",
    nr_driver_old: "requer driver NVIDIA 610.88+ (recomendado 616.64+) · instalado",
    nr_no_runtime: "nvngx_dlssnr.dll ausente ao lado do Legend-FAC.exe",
    nr_next_start: "vale no próximo início do jogo",
    conf_d3d12: "Um D3D12Core.dll estranho ao lado do Legend-FAC.exe conflita com o Agility SDK do Legend",
    conf_misplaced: "Arquivos do OptiScaler numa pasta onde não carregam",
    conf_several: "Há várias DLLs do OptiScaler ativas e só pode haver uma",
    conf_several_tip: "Desligar desativa todas; ligar traz uma de volta.",
    warn_version_dll: "O OptiScaler como version.dll pode fazer o jogo fechar ao iniciar (estouro de pilha). Desligue-o ou use outro dos nomes de arquivo dele. Nenhum nome funciona garantidamente em todos os PCs.",
    conf_nr_runtime: "Arquivo de Neural Rendering com nome ou pasta errados (deve ser nvngx_dlssnr.dll ao lado do Legend-FAC.exe)",
    fix: "Corrigir",
    links_heading: "Recomendado para sua GPU",
    third_party: "Terceiros",
    third_party_tip: "Mod de terceiros · não revisado pelo Legend · por sua conta e risco · não incluído nos downloads do Legend",
    install_hint: "Baixe, extraia ao lado do Legend-FAC.exe e clique em Reescanear.",
};

const OPTI_PL: OptiStrings = OptiStrings {
    tab_settings: "Ustawienia",
    tab_upscalers: "Upscalery i OptiScaler",
    state_active: "Aktywny",
    state_parked: "Wyłączony",
    state_absent: "Nie zainstalowano",
    variant_nr: "Wersja Neural Rendering",
    turn_off: "Wyłącz",
    turn_on: "Włącz",
    folder: "Folder",
    rescan: "Skanuj ponownie",
    optifg_on: "OptiFG włączony · generowanie klatek Legend wyłączone",
    optifg_off: "OptiFG wyłączony",
    nr_label: "DLSS 5 Neural Rendering",
    nr_needs_fork: "wymaga wersji OptiScaler z dlss-unlocked",
    nr_not_nvidia: "wymaga karty NVIDIA RTX",
    nr_driver_old: "wymaga sterownika NVIDIA 610.88+ (zalecany 616.64+) · zainstalowany",
    nr_no_runtime: "brak nvngx_dlssnr.dll obok Legend-FAC.exe",
    nr_next_start: "działa od następnego uruchomienia gry",
    conf_d3d12: "Obcy D3D12Core.dll obok Legend-FAC.exe koliduje z Agility SDK Legend",
    conf_misplaced: "Pliki OptiScaler w folderze, w którym się nie ładują",
    conf_several: "Aktywnych jest kilka bibliotek OptiScaler, a może być tylko jedna",
    conf_several_tip: "Wyłączenie odkłada wszystkie, włączenie przywraca jedną.",
    warn_version_dll: "OptiScaler jako version.dll może spowodować awarię gry przy starcie (przepełnienie stosu). Wyłącz go albo użyj innej z jego nazw pliku. Żadna nazwa nie gwarantuje działania na każdym komputerze.",
    conf_nr_runtime: "Plik Neural Rendering ma złą nazwę lub folder (musi być nvngx_dlssnr.dll obok Legend-FAC.exe)",
    fix: "Napraw",
    links_heading: "Polecane dla Twojej karty",
    third_party: "Zewnętrzny",
    third_party_tip: "Mod zewnętrzny · niesprawdzony przez Legend · na własne ryzyko · nie jest częścią pobrań Legend",
    install_hint: "Pobierz, rozpakuj obok Legend-FAC.exe i kliknij Skanuj ponownie.",
};

/// Localized labels for sharing settings presets as files (Q01).
#[derive(Debug, Clone, Copy)]
pub struct ShareStrings {
    pub menu: &'static str,
    pub export: &'static str,
    pub import: &'static str,
    pub import_tip: &'static str,
}

pub const fn share_strings(lang: UiLang) -> &'static ShareStrings {
    match lang {
        UiLang::En => &ShareStrings {
            menu: "Share preset",
            export: "Export preset…",
            import: "Import preset…",
            import_tip: "Backs up your files first, then merges only valid settings (Legend or LarpCity format)",
        },
        UiLang::De => &ShareStrings {
            menu: "Preset teilen",
            export: "Preset exportieren…",
            import: "Preset importieren…",
            import_tip: "Sichert zuerst deine Dateien und übernimmt dann nur gültige Einstellungen (Legend- oder LarpCity-Format)",
        },
        UiLang::Es => &ShareStrings {
            menu: "Compartir preset",
            export: "Exportar preset…",
            import: "Importar preset…",
            import_tip: "Primero respalda tus archivos y luego aplica solo ajustes válidos (formato Legend o LarpCity)",
        },
        UiLang::Fr => &ShareStrings {
            menu: "Partager un profil",
            export: "Exporter le profil…",
            import: "Importer un profil…",
            import_tip: "Sauvegarde d'abord vos fichiers, puis n'applique que les réglages valides (format Legend ou LarpCity)",
        },
        UiLang::Pt => &ShareStrings {
            menu: "Compartilhar preset",
            export: "Exportar preset…",
            import: "Importar preset…",
            import_tip: "Faz backup dos seus arquivos primeiro e depois aplica só ajustes válidos (formato Legend ou LarpCity)",
        },
        UiLang::Pl => &ShareStrings {
            menu: "Udostępnij profil",
            export: "Eksportuj profil…",
            import: "Importuj profil…",
            import_tip: "Najpierw tworzy kopię Twoich plików, potem stosuje tylko poprawne ustawienia (format Legend lub LarpCity)",
        },
    }
}

/// Localized copy for the Ray Reconstruction switch (Graphics page, Upscalers).
#[derive(Debug, Clone, Copy)]
pub struct RrStrings {
    pub experimental: &'static str,
    pub label: &'static str,
    pub tip: &'static str,
    pub ready: &'static str,
    pub file_missing: &'static str,
    pub needs_rtx: &'static str,
    pub needs_dlss: &'static str,
    pub summary_missing: &'static str,
}

pub const fn rr_strings(lang: UiLang) -> &'static RrStrings {
    match lang {
        UiLang::En => &RrStrings {
            experimental: "Experimental",
            label: "DLSS Ray Reconstruction",
            tip: "NVIDIA's denoiser for ray-traced reflections, in place of normal DLSS upscaling. Works from the next game start; there is no switch in the game.",
            ready: "Works from the next game start. Costs frame rate and memory: tight with 8 GB of video memory or 16 GB of RAM.",
            file_missing: "nvngx_dlssd.dll is missing in the dlss folder. Legend does not include it. Until you add it, normal DLSS runs.",
            needs_rtx: "Needs an NVIDIA RTX card.",
            needs_dlss: "Works only with NVIDIA DLSS as the upscaler.",
            summary_missing: "file missing",
        },
        UiLang::De => &RrStrings {
            experimental: "Experimentell",
            label: "DLSS Ray Reconstruction",
            tip: "NVIDIAs Entrauscher für Raytracing-Spiegelungen anstelle des normalen DLSS. Wirkt ab dem nächsten Spielstart, im Spiel gibt es keinen Schalter.",
            ready: "Wirkt ab dem nächsten Spielstart. Kostet Bildrate und Speicher: knapp bei 8 GB Videospeicher oder 16 GB RAM.",
            file_missing: "nvngx_dlssd.dll fehlt im Ordner dlss. Legend liefert sie nicht mit. Bis du sie einfügst, läuft normales DLSS.",
            needs_rtx: "Braucht eine NVIDIA-RTX-Karte.",
            needs_dlss: "Wirkt nur mit NVIDIA DLSS als Upscaler.",
            summary_missing: "Datei fehlt",
        },
        UiLang::Es => &RrStrings {
            experimental: "Experimental",
            label: "DLSS Ray Reconstruction",
            tip: "El eliminador de ruido de NVIDIA para reflejos con trazado de rayos, en lugar del DLSS normal. Actúa desde el próximo inicio del juego; dentro del juego no hay interruptor.",
            ready: "Actúa desde el próximo inicio del juego. Cuesta fotogramas y memoria: justo con 8 GB de memoria de vídeo o 16 GB de RAM.",
            file_missing: "Falta nvngx_dlssd.dll en la carpeta dlss. Legend no la incluye. Hasta que la añadas, funciona el DLSS normal.",
            needs_rtx: "Requiere una tarjeta NVIDIA RTX.",
            needs_dlss: "Solo funciona con NVIDIA DLSS como escalador.",
            summary_missing: "falta el archivo",
        },
        UiLang::Fr => &RrStrings {
            experimental: "Expérimental",
            label: "DLSS Ray Reconstruction",
            tip: "Le débruiteur de NVIDIA pour les reflets en ray tracing, à la place du DLSS normal. Actif au prochain démarrage du jeu ; il n'y a pas de réglage en jeu.",
            ready: "Actif au prochain démarrage du jeu. Coûte des images par seconde et de la mémoire : juste avec 8 Go de mémoire vidéo ou 16 Go de RAM.",
            file_missing: "nvngx_dlssd.dll manque dans le dossier dlss. Legend ne la fournit pas. Sans elle, le DLSS normal est utilisé.",
            needs_rtx: "Nécessite une carte NVIDIA RTX.",
            needs_dlss: "Fonctionne seulement avec NVIDIA DLSS comme upscaler.",
            summary_missing: "fichier manquant",
        },
        UiLang::Pt => &RrStrings {
            experimental: "Experimental",
            label: "DLSS Ray Reconstruction",
            tip: "O redutor de ruído da NVIDIA para reflexos com ray tracing, no lugar do DLSS normal. Vale a partir do próximo início do jogo; não há opção dentro do jogo.",
            ready: "Vale a partir do próximo início do jogo. Custa quadros por segundo e memória: apertado com 8 GB de memória de vídeo ou 16 GB de RAM.",
            file_missing: "Falta a nvngx_dlssd.dll na pasta dlss. O Legend não a inclui. Até você adicioná-la, roda o DLSS normal.",
            needs_rtx: "Precisa de uma placa NVIDIA RTX.",
            needs_dlss: "Só funciona com NVIDIA DLSS como upscaler.",
            summary_missing: "arquivo ausente",
        },
        UiLang::Pl => &RrStrings {
            experimental: "Eksperymentalne",
            label: "DLSS Ray Reconstruction",
            tip: "Odszumianie NVIDIA dla odbić ray tracing zamiast zwykłego DLSS. Działa od następnego uruchomienia gry, w grze nie ma przełącznika.",
            ready: "Działa od następnego uruchomienia gry. Kosztuje klatki i pamięć: ciasno przy 8 GB pamięci karty lub 16 GB RAM.",
            file_missing: "Brakuje nvngx_dlssd.dll w folderze dlss. Legend jej nie dołącza. Dopóki jej nie dodasz, działa zwykły DLSS.",
            needs_rtx: "Wymaga karty NVIDIA RTX.",
            needs_dlss: "Działa tylko z NVIDIA DLSS jako upscalerem.",
            summary_missing: "brak pliku",
        },
    }
}

/// Localized copy for what of NVIDIA's DLSS is missing and the popup that installs it.
#[derive(Debug, Clone, Copy)]
pub struct DlssStrings {
    pub missing_for_card: &'static str,
    pub not_included: &'static str,
    pub install_now: &'static str,
    pub title: &'static str,
    pub found: &'static str,
    pub missing: &'static str,
    pub not_needed: &'static str,
    /// `{tag}` stands for the release.
    pub source: &'static str,
    pub read_licence: &'static str,
    pub accept: &'static str,
    pub download: &'static str,
    pub downloading: &'static str,
    pub done: &'static str,
    /// `{files}` stands for the names.
    pub kept: &'static str,
    pub failed: &'static str,
    /// `{files}` stands for the names.
    pub partly: &'static str,
    pub wait: &'static str,
    pub in_game_folder: &'static str,
    pub all_there: &'static str,
    /// The chosen upscaler's name follows.
    pub upscaler_is: &'static str,
    pub use_dlss: &'static str,
    pub by_hand: &'static str,
    pub steps: [&'static str; 3],
    pub open_repo: &'static str,
    pub open_folder: &'static str,
    pub check_again: &'static str,
    pub streamline: &'static str,
}

pub const fn dlss_strings(lang: UiLang) -> &'static DlssStrings {
    match lang {
        UiLang::En => &DlssStrings {
            missing_for_card: "NVIDIA files are missing for your RTX card",
            not_included: "Legend does not include them, but can get them straight from NVIDIA.",
            install_now: "Install now",
            title: "Install NVIDIA DLSS",
            found: "Found",
            missing: "Missing",
            not_needed: "Not needed",
            source: "Legend does not include NVIDIA's files. They come straight from NVIDIA's official GitHub page (github.com/NVIDIA/DLSS, {tag}), and each one is checked before it goes into your dlss folder.",
            read_licence: "Read NVIDIA's license",
            accept: "I accept the NVIDIA RTX SDKs License",
            download: "Download & Install from NVIDIA",
            downloading: "Downloading",
            done: "Installed and checked. Takes effect from the next game start.",
            kept: "Already there and left unchanged: {files}.",
            failed: "Not installed. Try again, or add the files by hand.",
            partly: "Installed so far: {files}. Try again, or add the rest by hand.",
            wait: "NVIDIA's files are still being downloaded. Please wait until that is done.",
            in_game_folder: "This folder lies in the game's folder, or that cannot be ruled out. Legend puts none of NVIDIA's files there. Add the files by hand.",
            all_there: "Every file your card can use is here.",
            upscaler_is: "The upscaler is still set to",
            use_dlss: "Use DLSS",
            by_hand: "Or by hand",
            steps: [
                "Open NVIDIA's page and download the missing files.",
                "Put them into the dlss folder.",
                "Click \"Check again\".",
            ],
            open_repo: "Open NVIDIA DLSS Repo",
            open_folder: "Open dlss\\ folder",
            check_again: "Check again",
            streamline: "Optional for RTX 40/50: NVIDIA Streamline, NVIDIA's own way to Frame Generation. Its DLLs go into the streamline folder.",
        },
        UiLang::De => &DlssStrings {
            missing_for_card: "Für deine RTX-Karte fehlen NVIDIA-Dateien",
            not_included: "Legend liefert sie nicht mit, kann sie aber direkt von NVIDIA holen.",
            install_now: "Jetzt installieren",
            title: "NVIDIA DLSS installieren",
            found: "Gefunden",
            missing: "Fehlt",
            not_needed: "Nicht nötig",
            source: "Legend liefert keine NVIDIA-Dateien mit. Sie kommen direkt von NVIDIAs offizieller GitHub-Seite (github.com/NVIDIA/DLSS, {tag}). Jede wird geprüft, bevor sie in deinen Ordner dlss kommt.",
            read_licence: "NVIDIAs Lizenz lesen",
            accept: "Ich akzeptiere die NVIDIA RTX SDKs License",
            download: "Von NVIDIA laden & installieren",
            downloading: "Lade",
            done: "Installiert und geprüft. Wirkt ab dem nächsten Spielstart.",
            kept: "Schon vorhanden und unverändert gelassen: {files}.",
            failed: "Nicht installiert. Versuch es noch einmal oder füge die Dateien von Hand ein.",
            partly: "Bisher installiert: {files}. Versuch es noch einmal oder füge den Rest von Hand ein.",
            wait: "NVIDIAs Dateien werden noch geladen. Bitte warte, bis das fertig ist.",
            in_game_folder: "Dieser Ordner liegt im Spielordner, oder das lässt sich nicht ausschließen. Dort legt Legend keine NVIDIA-Dateien ab. Füge die Dateien von Hand ein.",
            all_there: "Alle Dateien, die deine Karte nutzen kann, sind da.",
            upscaler_is: "Als Upscaler ist noch eingestellt:",
            use_dlss: "DLSS nutzen",
            by_hand: "Oder von Hand",
            steps: [
                "Öffne NVIDIAs Seite und lade die fehlenden Dateien herunter.",
                "Lege sie in den Ordner dlss.",
                "Klicke auf „Erneut prüfen“.",
            ],
            open_repo: "NVIDIA-DLSS-Seite öffnen",
            open_folder: "Ordner dlss\\ öffnen",
            check_again: "Erneut prüfen",
            streamline: "Optional für RTX 40/50: NVIDIA Streamline, NVIDIAs eigener Weg zur Frame Generation. Die DLLs gehören in den Ordner streamline.",
        },
        UiLang::Es => &DlssStrings {
            missing_for_card: "Faltan archivos de NVIDIA para tu tarjeta RTX",
            not_included: "Legend no los incluye, pero los descarga de NVIDIA.",
            install_now: "Instalar ahora",
            title: "Instalar NVIDIA DLSS",
            found: "Encontrado",
            missing: "Falta",
            not_needed: "No hace falta",
            source: "Legend no incluye archivos de NVIDIA. Vienen directamente de la página oficial de NVIDIA en GitHub (github.com/NVIDIA/DLSS, {tag}) y cada uno se comprueba antes de entrar en tu carpeta dlss.",
            read_licence: "Leer la licencia de NVIDIA",
            accept: "Acepto la NVIDIA RTX SDKs License",
            download: "Descargar e instalar desde NVIDIA",
            downloading: "Descargando",
            done: "Instalado y comprobado. Se aplica a partir del próximo inicio del juego.",
            kept: "Ya estaba y no se ha cambiado: {files}.",
            failed: "No instalado. Inténtalo de nuevo o añade los archivos a mano.",
            partly: "Instalado hasta ahora: {files}. Inténtalo de nuevo o añade el resto a mano.",
            wait: "Los archivos de NVIDIA aún se están descargando. Espera a que termine.",
            in_game_folder: "Esta carpeta está en la carpeta del juego, o no se puede descartar. Legend no pone allí archivos de NVIDIA. Añade los archivos a mano.",
            all_there: "Están todos los archivos que tu tarjeta puede usar.",
            upscaler_is: "El escalador elegido sigue siendo",
            use_dlss: "Usar DLSS",
            by_hand: "O a mano",
            steps: [
                "Abre la página de NVIDIA y descarga los archivos que faltan.",
                "Ponlos en la carpeta dlss.",
                "Pulsa «Comprobar de nuevo».",
            ],
            open_repo: "Abrir la página de NVIDIA DLSS",
            open_folder: "Abrir carpeta dlss\\",
            check_again: "Comprobar de nuevo",
            streamline: "Opcional para RTX 40/50: NVIDIA Streamline, la vía propia de NVIDIA para Frame Generation. Sus DLL van en la carpeta streamline.",
        },
        UiLang::Fr => &DlssStrings {
            missing_for_card: "Des fichiers NVIDIA manquent pour votre carte RTX",
            not_included: "Legend ne les fournit pas, mais peut les récupérer directement chez NVIDIA.",
            install_now: "Installer maintenant",
            title: "Installer NVIDIA DLSS",
            found: "Trouvé",
            missing: "Manquant",
            not_needed: "Non requis",
            source: "Legend ne fournit aucun fichier NVIDIA. Ils viennent directement de la page GitHub officielle de NVIDIA (github.com/NVIDIA/DLSS, {tag}) et chacun est vérifié avant d'aller dans votre dossier dlss.",
            read_licence: "Lire la licence de NVIDIA",
            accept: "J'accepte la NVIDIA RTX SDKs License",
            download: "Télécharger et installer depuis NVIDIA",
            downloading: "Téléchargement",
            done: "Installé et vérifié. Actif au prochain démarrage du jeu.",
            kept: "Déjà présent et laissé tel quel : {files}.",
            failed: "Non installé. Réessayez ou ajoutez les fichiers à la main.",
            partly: "Installé jusqu'ici : {files}. Réessayez ou ajoutez le reste à la main.",
            wait: "Les fichiers de NVIDIA sont encore en cours de téléchargement. Attendez la fin.",
            in_game_folder: "Ce dossier se trouve dans le dossier du jeu, ou cela ne peut être exclu. Legend n'y place aucun fichier de NVIDIA. Ajoutez les fichiers à la main.",
            all_there: "Tous les fichiers utilisables par votre carte sont là.",
            upscaler_is: "L'upscaler choisi est toujours",
            use_dlss: "Utiliser DLSS",
            by_hand: "Ou à la main",
            steps: [
                "Ouvrez la page de NVIDIA et téléchargez les fichiers manquants.",
                "Mettez-les dans le dossier dlss.",
                "Cliquez sur « Vérifier à nouveau ».",
            ],
            open_repo: "Ouvrir la page NVIDIA DLSS",
            open_folder: "Ouvrir le dossier dlss\\",
            check_again: "Vérifier à nouveau",
            streamline: "Facultatif pour RTX 40/50 : NVIDIA Streamline, la voie propre à NVIDIA pour la Frame Generation. Ses DLL vont dans le dossier streamline.",
        },
        UiLang::Pt => &DlssStrings {
            missing_for_card: "Faltam arquivos da NVIDIA para a sua placa RTX",
            not_included: "O Legend não os inclui, mas pode baixá-los direto da NVIDIA.",
            install_now: "Instalar agora",
            title: "Instalar NVIDIA DLSS",
            found: "Encontrado",
            missing: "Ausente",
            not_needed: "Não precisa",
            source: "O Legend não inclui arquivos da NVIDIA. Eles vêm direto da página oficial da NVIDIA no GitHub (github.com/NVIDIA/DLSS, {tag}), e cada um é verificado antes de ir para a sua pasta dlss.",
            read_licence: "Ler a licença da NVIDIA",
            accept: "Aceito a NVIDIA RTX SDKs License",
            download: "Baixar e instalar da NVIDIA",
            downloading: "Baixando",
            done: "Instalado e verificado. Vale a partir do próximo início do jogo.",
            kept: "Já existia e não foi alterado: {files}.",
            failed: "Não instalado. Tente de novo ou adicione os arquivos à mão.",
            partly: "Instalado até agora: {files}. Tente de novo ou adicione o resto à mão.",
            wait: "Os arquivos da NVIDIA ainda estão sendo baixados. Aguarde o fim.",
            in_game_folder: "Esta pasta fica na pasta do jogo, ou isso não pode ser descartado. O Legend não coloca arquivos da NVIDIA lá. Adicione os arquivos à mão.",
            all_there: "Todos os arquivos que sua placa pode usar estão aqui.",
            upscaler_is: "O upscaler escolhido ainda é",
            use_dlss: "Usar DLSS",
            by_hand: "Ou à mão",
            steps: [
                "Abra a página da NVIDIA e baixe os arquivos que faltam.",
                "Coloque-os na pasta dlss.",
                "Clique em \"Verificar de novo\".",
            ],
            open_repo: "Abrir a página NVIDIA DLSS",
            open_folder: "Abrir pasta dlss\\",
            check_again: "Verificar de novo",
            streamline: "Opcional para RTX 40/50: NVIDIA Streamline, o caminho próprio da NVIDIA para Frame Generation. As DLLs vão para a pasta streamline.",
        },
        UiLang::Pl => &DlssStrings {
            missing_for_card: "Brakuje plików NVIDIA dla Twojej karty RTX",
            not_included: "Legend ich nie dołącza, ale może je pobrać prosto od NVIDIA.",
            install_now: "Zainstaluj teraz",
            title: "Zainstaluj NVIDIA DLSS",
            found: "Znaleziono",
            missing: "Brak",
            not_needed: "Niepotrzebny",
            source: "Legend nie dołącza plików NVIDIA. Pochodzą prosto z oficjalnej strony NVIDIA na GitHubie (github.com/NVIDIA/DLSS, {tag}), a każdy jest sprawdzany, zanim trafi do folderu dlss.",
            read_licence: "Przeczytaj licencję NVIDIA",
            accept: "Akceptuję NVIDIA RTX SDKs License",
            download: "Pobierz i zainstaluj od NVIDIA",
            downloading: "Pobieranie",
            done: "Zainstalowano i sprawdzono. Działa od następnego uruchomienia gry.",
            kept: "Już istnieje i pozostaje bez zmian: {files}.",
            failed: "Nie zainstalowano. Spróbuj ponownie albo dodaj pliki ręcznie.",
            partly: "Dotąd zainstalowano: {files}. Spróbuj ponownie albo dodaj resztę ręcznie.",
            wait: "Pliki NVIDIA są jeszcze pobierane. Poczekaj na koniec.",
            in_game_folder: "Ten folder leży w folderze gry albo nie można tego wykluczyć. Legend nie umieszcza tam plików NVIDIA. Dodaj pliki ręcznie.",
            all_there: "Są wszystkie pliki, których może użyć Twoja karta.",
            upscaler_is: "Nadal wybrany upscaler:",
            use_dlss: "Użyj DLSS",
            by_hand: "Albo ręcznie",
            steps: [
                "Otwórz stronę NVIDIA i pobierz brakujące pliki.",
                "Włóż je do folderu dlss.",
                "Kliknij „Sprawdź ponownie”.",
            ],
            open_repo: "Otwórz stronę NVIDIA DLSS",
            open_folder: "Otwórz folder dlss\\",
            check_again: "Sprawdź ponownie",
            streamline: "Opcjonalnie dla RTX 40/50: NVIDIA Streamline, własna droga NVIDIA do Frame Generation. Jego pliki DLL trafiają do folderu streamline.",
        },
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn all_languages_have_preset_share_labels() {
        for lang in UiLang::ALL {
            let s = share_strings(lang);
            assert!(!s.menu.is_empty() && !s.export.is_empty() && !s.import.is_empty() && !s.import_tip.is_empty());
        }
    }

    #[test]
    fn all_languages_have_complete_optiscaler_copy() {
        for lang in UiLang::ALL {
            let o = opti_strings(lang);
            for s in [
                o.tab_settings, o.tab_upscalers,
                o.state_active, o.state_parked, o.state_absent, o.variant_nr, o.turn_off, o.turn_on,
                o.folder, o.rescan, o.optifg_on, o.optifg_off, o.nr_label, o.nr_needs_fork,
                o.nr_not_nvidia, o.nr_driver_old, o.nr_no_runtime, o.nr_next_start, o.conf_d3d12,
                o.conf_misplaced, o.conf_several, o.conf_several_tip, o.warn_version_dll, o.conf_nr_runtime, o.fix, o.links_heading, o.third_party,
                o.third_party_tip, o.install_hint,
            ] {
                assert!(!s.is_empty(), "{lang:?}");
            }
            assert!(o.warn_version_dll.contains("version.dll"), "{lang:?}");
        }
    }

    #[test]
    fn all_languages_have_the_ray_reconstruction_copy() {
        for lang in UiLang::ALL {
            let r = rr_strings(lang);
            for s in [
                r.experimental, r.label, r.tip, r.ready, r.file_missing, r.needs_rtx, r.needs_dlss, r.summary_missing,
            ] {
                assert!(!s.is_empty(), "{lang:?}");
            }
            // The file and the folder are named as they are on the disk in every language.
            let library = crate::ray_reconstruction::LIBRARY;
            assert!(r.file_missing.contains(library) && r.file_missing.replace(library, "").contains(" dlss"), "{lang:?}");
            if lang != UiLang::En {
                let en = rr_strings(UiLang::En);
                assert!(r.tip != en.tip && r.ready != en.ready && r.file_missing != en.file_missing, "{lang:?}");
            }
        }
    }

    #[test]
    fn all_languages_have_the_dlss_install_copy() {
        let all = |t: &DlssStrings| {
            let mut all = vec![
                t.missing_for_card, t.not_included, t.install_now, t.title, t.found, t.missing, t.not_needed, t.source,
                t.read_licence, t.accept, t.download, t.downloading, t.done, t.kept, t.failed, t.partly,
                t.wait, t.in_game_folder, t.all_there, t.upscaler_is,
                t.use_dlss, t.by_hand, t.open_repo, t.open_folder, t.check_again, t.streamline,
            ];
            all.extend(t.steps);
            all
        };
        let en = all(dlss_strings(UiLang::En));
        for lang in UiLang::ALL {
            let t = dlss_strings(lang);
            for (text, english) in all(t).into_iter().zip(&en) {
                assert!(!text.is_empty() && (lang == UiLang::En || text != *english), "{lang:?}: {text:?}");
            }
            // The licence by its own name, the source, the folder and the buttons the steps speak of.
            assert!(t.accept.contains("NVIDIA RTX SDKs License"), "{lang:?}");
            assert!(t.kept.contains("{files}") && t.partly.contains("{files}"), "{lang:?}");
            assert!(t.source.contains("github.com/NVIDIA/DLSS, {tag}") && t.source.contains("dlss"), "{lang:?}");
            assert!(t.steps[1].contains(" dlss") && t.steps[2].contains(t.check_again), "{lang:?}");
            assert!(t.open_folder.contains("dlss\\") && t.streamline.contains("RTX 40/50"), "{lang:?}");
        }
    }

    #[test]
    fn all_languages_have_non_empty_preset_benefits() {
        for lang in UiLang::ALL {
            let s = strings(lang);
            assert!(!s.nav_play.is_empty());
            assert!(!s.btn_play.is_empty());
            for preset in HardwarePreset::ALL {
                assert!(!preset_subtitle(preset, lang).is_empty());
                let b = preset_benefits(preset, lang);
                assert!(!b.tagline.is_empty());
                for pt in b.points {
                    assert!(!pt.is_empty());
                }
            }
        }
    }

    #[test]
    fn all_languages_say_what_the_hardware_check_is_doing() {
        let en = strings(UiLang::En);
        for lang in UiLang::ALL {
            let s = strings(lang);
            for (text, english) in [(s.probe_checking, en.probe_checking), (s.probe_failed, en.probe_failed)] {
                assert!(!text.is_empty() && (lang == UiLang::En || text != english), "{lang:?}: {text:?}");
            }
        }
    }

    #[test]
    fn windows_primary_lang_maps_all_six_languages() {
        assert_eq!(UiLang::from_windows_primary_lang(0x09), UiLang::En);
        assert_eq!(UiLang::from_windows_primary_lang(0x07), UiLang::De);
        assert_eq!(UiLang::from_windows_primary_lang(0x0A), UiLang::Es);
        assert_eq!(UiLang::from_windows_primary_lang(0x0C), UiLang::Fr);
        assert_eq!(UiLang::from_windows_primary_lang(0x16), UiLang::Pt);
        assert_eq!(UiLang::from_windows_primary_lang(0x15), UiLang::Pl);
        assert_eq!(UiLang::from_windows_primary_lang(0x11), UiLang::En); // fallback
    }
}
