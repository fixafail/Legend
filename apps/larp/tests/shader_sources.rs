#[path = "../build_support/shader_sources.rs"]
mod shader_sources;

#[test]
fn missing_replacement_sources_are_an_error() {
    let root = std::env::temp_dir().join(format!(
        "larp-build-test-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .expect("system clock after Unix epoch")
            .as_nanos()
    ));
    std::fs::create_dir_all(&root).expect("temporary test directory");
    let missing = root.join("missing-replacement-sources");
    let error = shader_sources::source_files(&missing).unwrap_err();
    let _ = std::fs::remove_dir_all(&root);
    assert!(error.contains("cannot read replacement shader sources"));
    assert!(error.contains(&*missing.to_string_lossy()));
}

#[test]
fn an_error_while_listing_is_an_error() {
    let sources = std::path::Path::new("shaders/replace");
    let entries = vec![
        Ok(sources.join("0123456789abcdef.compute.views")),
        Err(std::io::Error::other("injected read error")),
        Ok(sources.join("fedcba9876543210.pixel.hlsl")),
    ];
    let error = shader_sources::collect_paths(sources, entries.into_iter()).unwrap_err();
    assert!(error.contains("cannot enumerate replacement shader sources"));
    assert!(error.contains("injected read error"));
}

#[test]
fn a_full_listing_keeps_every_path() {
    let sources = std::path::Path::new("shaders/replace");
    let paths = vec![
        sources.join("0123456789abcdef.compute.views"),
        sources.join("fedcba9876543210.pixel.hlsl"),
    ];
    let listed = shader_sources::collect_paths(sources, paths.clone().into_iter().map(Ok)).unwrap();
    assert_eq!(listed, paths);
}

#[test]
fn a_define_is_found_through_quoted_includes_and_nowhere_else() {
    use std::path::{Path, PathBuf};
    let dir = Path::new("shaders/replace");
    let files = [
        (dir.join("counts.hlsli"), "#ifdef LARP_RT_COUNTS\nRWByteAddressBuffer c : register(u252, space1);\n#endif\n"),
        (dir.join("outer.hlsli"), "  #include \"counts.hlsli\"\n"),
        (dir.join("loop.hlsli"), "#include \"loop.hlsli\"\n"),
        (dir.join("plain.hlsli"), "float f;\n"),
    ];
    let reads: std::cell::RefCell<Vec<PathBuf>> = std::cell::RefCell::default();
    let mut read = |path: &Path| {
        reads.borrow_mut().push(path.to_owned());
        files.iter().find(|(p, _)| p == path).map(|(_, text)| (*text).to_owned())
    };
    let needle = "LARP_RT_COUNTS";
    assert!(shader_sources::mentions("#ifdef LARP_RT_COUNTS\n#endif\n", dir, needle, &mut read));
    assert!(shader_sources::mentions("#include \"counts.hlsli\"\nvoid main() {}\n", dir, needle, &mut read));
    // Two levels down.
    assert!(shader_sources::mentions("#include \"outer.hlsli\"\n", dir, needle, &mut read));
    // An include of itself is read once, and a file that does not read holds nothing.
    reads.borrow_mut().clear();
    assert!(!shader_sources::mentions(
        "#include \"loop.hlsli\"\n#include \"missing.hlsli\"\n#include \"plain.hlsli\"\n",
        dir,
        needle,
        &mut read
    ));
    assert_eq!(*reads.borrow(), vec![dir.join("loop.hlsli"), dir.join("missing.hlsli"), dir.join("plain.hlsli")]);
    // A system include (<...>) is not one of ours.
    assert!(!shader_sources::mentions("#include <counts.hlsli>\n", dir, needle, &mut read));
}

#[test]
fn view_heap_layout_can_come_from_a_shared_header() {
    use std::path::Path;
    let dir = Path::new("shaders/replace");
    let mut read = |file: &Path| {
        (file == dir.join("shadow.hlsli")).then(|| "#include \"view_heap_layout.hlsli\"".to_owned())
    };
    assert!(shader_sources::mentions(
        "#include \"shadow.hlsli\"",
        dir,
        "view_heap_layout.hlsli",
        &mut read
    ));
    assert!(!shader_sources::mentions(
        "#include \"math.hlsli\"",
        dir,
        "view_heap_layout.hlsli",
        &mut read
    ));
}

/// A product's upper half comes from `high_product` (`high_product.hlsli`, which says why):
/// no replacement multiplies in 64 bits.
#[test]
fn no_replacement_multiplies_in_64_bits() {
    let sources = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../shaders/replace");
    let mut helped = 0;
    for entry in std::fs::read_dir(&sources).expect("replacement sources") {
        let path = entry.expect("a listed source").path();
        if !path.extension().is_some_and(|e| e == "hlsl" || e == "hlsli") {
            continue;
        }
        let text = std::fs::read_to_string(&path).expect("a readable source");
        helped += usize::from(text.contains("#include \"high_product.hlsli\""));
        for (number, line) in text.lines().enumerate() {
            let code = line.split("//").next().unwrap_or_default();
            let literal = code.match_indices("ull").any(|(at, _)| code[..at].ends_with(|c: char| c.is_ascii_digit()));
            let wide = code.contains("int64_t") || literal;
            assert!(!(wide && code.contains(" * ")), "{}:{}: {line}", path.display(), number + 1);
        }
    }
    assert_eq!(helped, 45, "programs that use high_product");
}
