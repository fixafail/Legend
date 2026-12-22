//! Separate test process: the first query latches a process-wide render scale.
use larp_gpu::dlss;

#[test]
fn default_upscaler_scale_survives_an_explicit_mode_and_reset() {
    assert_eq!((dlss::DEFAULT_SCALE as f32).to_bits(), 0x3f2a_aaab);
    assert_eq!(dlss::render_size(1920, 1080), (1280, 720));
    assert_eq!(dlss::render_size(2560, 1440), (1712, 960));
    assert_eq!(dlss::render_size(3840, 2160), (2560, 1440));

    dlss::ask_scale(0.5);
    assert_eq!(dlss::render_size(2560, 1440), (1712, 960));
    dlss::resetting();
    assert_eq!(dlss::render_size(2560, 1440), (1280, 720));

    dlss::ask_scale(dlss::DEFAULT_SCALE);
    dlss::resetting();
    assert_eq!(dlss::render_size(2560, 1440), (1712, 960));
}
