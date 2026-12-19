// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

use super::*;

/// The looks as they are in the source tree.
fn sources() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../luts")
}

fn small(head: &str, entries: usize) -> String {
    let mut text = head.to_owned();
    for i in 0..entries {
        text.push_str(&format!("{} {} {}\n", i % 2, i / 2 % 2, i / 4));
    }
    text
}

/// The ten that come along: all there and nothing else, each whole, each as the menu names it.
#[test]
fn the_ten_looks_that_come_along_are_whole() {
    let folder = sources();
    assert_eq!(list(&folder), OURS.map(|o| o.0.to_owned()));
    for (file, name) in OURS {
        let began = std::time::Instant::now();
        let look = read(&file_of(&folder, file).unwrap()).unwrap_or_else(|e| panic!("{file}: {e}"));
        println!("{file}: {:.1} ms", began.elapsed().as_secs_f64() * 1e3);
        assert_eq!((look.edge, look.low, look.high), (33, [0.0; 3], [1.0; 3]), "{file}");
        assert_eq!(look.entries.len(), 35_937, "{file}");
        assert!(look.name.starts_with("DAEDAL "), "{file}: {}", look.name);
        assert!(look.entries.iter().flatten().all(|v| (0.0..=1.0).contains(v)), "{file}");
        // Red runs fastest, and grey gets brighter all along: made for a gamma picture of 0 to 1.
        let at = |r: usize, g: usize, b: usize| look.entries[r + 33 * (g + 33 * b)];
        assert!(at(32, 0, 0)[0] > at(0, 0, 0)[0] + 0.3 && at(0, 0, 32)[2] > at(0, 0, 0)[2] + 0.3, "{file}");
        let light = |i: usize| at(i, i, i).iter().sum::<f32>();
        assert!((1..33).all(|i| light(i) > light(i - 1)), "{file}");
        assert!(light(0) < 0.3 && light(32) > 2.4, "{file}");
        assert!((light(16) / 3.0 - 0.5).abs() < 0.2, "{file}: {}", light(16) / 3.0);
        assert_eq!(name_of(file), name);
    }
}

#[test]
fn a_look_is_read_however_it_is_written() {
    // A byte order mark, Windows' line ends, comments, tabs, small letters, words of others.
    let text = "\u{FEFF}# made by hand\r\nTITLE \"My look\"\r\n\r\nlut_3d_size 2\r\nMADE_WITH something 1 2 3\r\nDOMAIN_MIN -0.5 0 0\r\nDOMAIN_MAX 1.5 1 2\r\n";
    let body = small("", 8).replace(' ', "\t ").replace('\n', "  \r\n# between\r\n");
    let look = parse(format!("{text}{body}").as_bytes()).unwrap();
    assert_eq!((look.name.as_str(), look.edge), ("My look", 2));
    assert_eq!((look.low, look.high), ([-0.5, 0.0, 0.0], [1.5, 1.0, 2.0]));
    assert_eq!(look.entries[1], [1.0, 0.0, 0.0], "red runs fastest");
    assert_eq!(look.entries[4], [0.0, 0.0, 1.0]);
    // No title, no last line end, numbers of every form, a range for all three.
    let numbers = small("LUT_3D_SIZE 2\nLUT_3D_INPUT_RANGE 0.0 1.5\n", 7) + "1e0 -.5 +1.25";
    let look = parse(numbers.as_bytes()).unwrap();
    assert_eq!((look.name.as_str(), look.high, look.entries[7]), ("", [1.5; 3], [1.0, -0.5, 1.25]));
}

#[test]
fn what_is_no_look_says_why() {
    let why = |text: &str| parse(text.as_bytes()).unwrap_err();
    assert_eq!(why(""), "no LUT_3D_SIZE in it");
    assert_eq!(why("hello\nworld\n"), "no LUT_3D_SIZE in it");
    assert_eq!(why("LUT_1D_SIZE 1024\n0 0 0\n"), "line 1: a one-dimensional table, only LUT_3D_SIZE is read");
    assert_eq!(why("0 0 0\nLUT_3D_SIZE 2\n"), "line 1: entries before LUT_3D_SIZE");
    for size in ["", "1", "130", "-2", "2 2", "99999999999999", "two"] {
        assert_eq!(why(&format!("LUT_3D_SIZE {size}\n")), "line 1: a size of 2 to 129 is read", "{size}");
    }
    assert_eq!(why("LUT_3D_SIZE 2\nLUT_3D_SIZE 3\n"), "line 2: a second LUT_3D_SIZE");
    assert_eq!(why(&small("LUT_3D_SIZE 2\n", 7)), "7 entries of 8");
    assert_eq!(why(&small("LUT_3D_SIZE 2\n", 9)), "line 10: more entries than LUT_3D_SIZE says");
    for entry in ["0 0", "0 0 0 0", "0 0 x", "0 0 nan", "0 inf 0", "nan 0 0", "1e99 0 0"] {
        assert_eq!(why(&format!("LUT_3D_SIZE 2\n{entry}\n")), "line 2: not three numbers", "{entry}");
    }
    assert_eq!(why(&small("LUT_3D_SIZE 2\nDOMAIN_MAX 1 0 1\n", 8)), "DOMAIN_MAX is not above DOMAIN_MIN");
    assert_eq!(why(&small("LUT_3D_SIZE 2\nLUT_3D_INPUT_RANGE 1 0\n", 8)), "DOMAIN_MAX is not above DOMAIN_MIN");
    assert_eq!(why(&small("LUT_3D_SIZE 2\nDOMAIN_MIN 0 0\n", 8)), "line 2: not three numbers");
    assert_eq!(parse(b"PK\x03\x04\0\0").unwrap_err(), "not a text file");
}

#[test]
fn the_largest_look_is_read_and_a_larger_file_is_not() {
    let mut text = String::from("LUT_3D_SIZE 129\n");
    for i in 0..129u32.pow(3) {
        text.push_str(if i % 2 == 0 { "0.1 0.2 0.3\n" } else { "0.25 0.5 1\n" });
    }
    assert_eq!(parse(text.as_bytes()).unwrap().entries.len(), 2_146_689);
    assert!(read(Path::new("no such file.cube")).is_err());
}

#[test]
fn a_look_is_kept_by_its_name_or_where_it_is() {
    let folder = Path::new(r"C:\Legend\luts");
    let both = |file: &str, value: &str| {
        assert_eq!(kept_as(folder, Path::new(file)).as_deref(), Some(value), "{file}");
        assert_eq!(file_of(folder, value).unwrap(), Path::new(file).with_extension("cube"), "{value}");
    };
    both(r"C:\Legend\luts\04-Forest-45.cube", "04-Forest-45");
    both(r"C:\Legend\luts\my; own #1.cube", "my; own #1");
    both(r"D:\Looks\film.cube", r"D:\Looks\film.cube");
    // A name that means no look is kept as its path.
    both(r"C:\Legend\luts\Off.cube", r"C:\Legend\luts\Off.cube");
    both(r"C:\Legend\luts\more\film.cube", r"C:\Legend\luts\more\film.cube");
    assert_eq!(kept_as(folder, Path::new(r"\\server\looks\film.cube")), None);
    assert_eq!(kept_as(folder, Path::new(r"D:\Looks\film.ini")), None);
    // Nothing that leaves the folder by its name, reaches for a network or is another kind of file.
    for value in ["", "default", "OFF", r"..\x", "../x", r"\\server\looks\film.cube", "C:film", r"C:\Windows\win.ini", r"\\?\C:\x.cube"] {
        assert_eq!(file_of(folder, value), None, "{value}");
    }
    assert_eq!(name_of("02-teal_orange-30"), "Teal & Orange");
    assert_eq!(name_of("my own"), "my own");
    assert_eq!(name_of(r"D:\Looks\film.x.cube"), "film.x");
}

/// A "file" of a device's name may never answer: it is not even asked for.
#[test]
fn a_device_is_no_look() {
    for name in ["con", "AUX", "nul.cube", "Com1", "lpt9.x", "COM\u{b2}", "PRN ", "CONIN$"] {
        assert!(is_device(name), "{name}");
    }
    for name in ["", "cold", "COM", "COM10", "comx", "nullify", "auxiliary", "04-Forest-45", "my.con"] {
        assert!(!is_device(name), "{name}");
    }
    assert!(!can_be("aux") && !can_be("C:\\looks\\nul.cube") && !can_be("C:\\con\\x.cube"));
    assert!(can_be("04-Forest-45") && can_be("C:\\looks\\x.cube"));
}

/// Chosen one after the other, the last one counts; one that cannot be read says why and leaves
/// the title's own picture, as none does.
#[test]
fn the_look_chosen_last_counts() {
    let _held = crate::settings::test_globals();
    let wait = |done: &dyn Fn(&Work) -> bool| {
        let began = std::time::Instant::now();
        while !done(&lock(&WORK)) {
            assert!(began.elapsed().as_secs() < 20, "the thread ends");
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
    };
    for (value, _) in OURS {
        choose(Some(value));
    }
    choose(Some("no such look"));
    wait(&|w| !w.running);
    assert!(failed().is_some());
    assert!(news() && !news());
    choose(Some(OURS[3].0));
    wait(&|w| !w.running);
    // (The folder of a program being tested is found through the source tree, where there is one.)
    assert_eq!(failed().is_none(), folder().join("04-Forest-45.cube").is_file());
    choose(None);
    assert_eq!((failed(), lock(&WORK).running), (None, false));
}
