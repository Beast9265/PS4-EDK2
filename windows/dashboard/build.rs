use std::{collections::BTreeMap, env, fs, path::PathBuf, process::Command};

fn main() {
    // The Fluent style of Slint's standard widgets: the WinUI 3 look (controls, typography, accent colour).
    let config = slint_build::CompilerConfiguration::new().with_style("fluent".into());
    slint_build::compile_with_config("ui/app.slint", config).expect("Slint UI");

    // Windows: the icon, the manifest (per-monitor DPI, common controls v6, asInvoker) and the version resource.
    if env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("windows") {
        return;
    }
    println!("cargo:rerun-if-changed=res");
    if env::var("CARGO_CFG_TARGET_ENV").as_deref() == Ok("gnu") {
        // GNU target (CI): llvm-rc makes the .res; res_to_coff below turns it into the COFF .rsrc object that
        // cvtres / windres would, so neither binutils nor MSVC is needed.
        let out = PathBuf::from(env::var("OUT_DIR").unwrap());
        let res = out.join("app.res");
        let obj = out.join("app-res.o");
        let mut cmd = Command::new("llvm-rc");
        cmd.args(["/nologo", "/fo"]).arg(&res).arg("res/app.rc");
        let st = cmd.status().unwrap_or_else(|e| panic!("{cmd:?}: {e}"));
        assert!(st.success(), "{cmd:?}: {st}");
        fs::write(&obj, res_to_coff(&fs::read(&res).unwrap())).unwrap();
        println!("cargo:rustc-link-arg-bins={}", obj.display());
    } else {
        embed_resource::compile("res/app.rc", embed_resource::NONE)
            .manifest_optional()
            .expect("resources");
    }
}

fn u16_at(b: &[u8], o: usize) -> u16 { u16::from_le_bytes([b[o], b[o + 1]]) }
fn u32_at(b: &[u8], o: usize) -> u32 { u32::from_le_bytes(b[o..o + 4].try_into().unwrap()) }

/// A .res type or name: only ordinals (0xFFFF, id), which is all app.rc uses.
fn ordinal(b: &[u8], o: usize) -> (u16, usize) {
    assert_eq!(u16_at(b, o), 0xFFFF, "res_to_coff: named resources are not supported");
    (u16_at(b, o + 2), o + 4)
}

/// .res (a list of resource headers + data) to an x86-64 COFF object with one .rsrc section: the resource
/// directory (type -> name -> language), the data entries, whose RVAs are ADDR32NB relocations against the
/// section symbol, and the data.
fn res_to_coff(res: &[u8]) -> Vec<u8> {
    // (type, name, lang) -> data
    let mut items: BTreeMap<u16, BTreeMap<u16, BTreeMap<u16, &[u8]>>> = BTreeMap::new();
    let mut o = 0;
    while o + 8 <= res.len() {
        let size = u32_at(res, o) as usize;
        let hsize = u32_at(res, o + 4) as usize;
        let (ty, p) = ordinal(res, o + 8);
        let (name, _) = ordinal(res, p);
        let lang = u16_at(res, o + hsize - 12);
        let data = &res[o + hsize..o + hsize + size];
        if !(ty == 0 && size == 0) {
            items.entry(ty).or_default().entry(name).or_default().insert(lang, data);
        }
        o = (o + hsize + size + 3) & !3;
    }

    // layout: all directories, then the data entries, then the data (8-aligned)
    let dir = |n: usize| 16 + 8 * n;
    let mut dirs_len = dir(items.len());
    for names in items.values() {
        dirs_len += dir(names.len());
        for langs in names.values() {
            dirs_len += dir(langs.len());
        }
    }
    let leaves: usize = items.values().flat_map(|n| n.values()).map(|l| l.len()).sum();
    let mut data_off = dirs_len + 16 * leaves;

    let mut sec = vec![0u8; data_off];
    let mut relocs = Vec::new();
    let put32 = |s: &mut Vec<u8>, at: usize, v: u32| s[at..at + 4].copy_from_slice(&v.to_le_bytes());
    let header = |s: &mut Vec<u8>, at: usize, n: usize| s[at + 14..at + 16].copy_from_slice(&(n as u16).to_le_bytes());

    let mut next_dir = dir(items.len());
    let mut next_leaf = dirs_len;
    header(&mut sec, 0, items.len());
    for (i, (ty, names)) in items.iter().enumerate() {
        let tdir = next_dir;
        next_dir += dir(names.len());
        put32(&mut sec, 16 + 8 * i, *ty as u32);
        put32(&mut sec, 16 + 8 * i + 4, 0x8000_0000 | tdir as u32);
        header(&mut sec, tdir, names.len());
        for (j, (name, langs)) in names.iter().enumerate() {
            let ndir = next_dir;
            next_dir += dir(langs.len());
            put32(&mut sec, tdir + 16 + 8 * j, *name as u32);
            put32(&mut sec, tdir + 16 + 8 * j + 4, 0x8000_0000 | ndir as u32);
            header(&mut sec, ndir, langs.len());
            for (k, (lang, data)) in langs.iter().enumerate() {
                let leaf = next_leaf;
                next_leaf += 16;
                put32(&mut sec, ndir + 16 + 8 * k, *lang as u32);
                put32(&mut sec, ndir + 16 + 8 * k + 4, leaf as u32);
                data_off = (data_off + 7) & !7;
                put32(&mut sec, leaf, data_off as u32); // RVA: relocated
                put32(&mut sec, leaf + 4, data.len() as u32);
                relocs.push(leaf as u32);
                sec.resize(data_off, 0);
                sec.extend_from_slice(data);
                data_off += data.len();
            }
        }
    }

    // COFF: file header, one section header, section data, relocations, symbol table, string table
    let raw = 20 + 40;
    let rel = raw + sec.len();
    let sym = rel + 10 * relocs.len();
    let mut f = Vec::new();
    f.extend_from_slice(&0x8664u16.to_le_bytes()); // machine
    f.extend_from_slice(&1u16.to_le_bytes()); // sections
    f.extend_from_slice(&0u32.to_le_bytes()); // timestamp
    f.extend_from_slice(&(sym as u32).to_le_bytes());
    f.extend_from_slice(&2u32.to_le_bytes()); // symbols (the section symbol and its aux record)
    f.extend_from_slice(&[0; 4]); // optional header size, characteristics
    f.extend_from_slice(b".rsrc\0\0\0");
    f.extend_from_slice(&[0; 8]); // virtual size, address
    f.extend_from_slice(&(sec.len() as u32).to_le_bytes());
    f.extend_from_slice(&(raw as u32).to_le_bytes());
    f.extend_from_slice(&(rel as u32).to_le_bytes());
    f.extend_from_slice(&0u32.to_le_bytes()); // line numbers
    f.extend_from_slice(&(relocs.len() as u16).to_le_bytes());
    f.extend_from_slice(&0u16.to_le_bytes());
    f.extend_from_slice(&0x4000_0040u32.to_le_bytes()); // initialized data, read
    f.extend_from_slice(&sec);
    for r in &relocs {
        f.extend_from_slice(&r.to_le_bytes());
        f.extend_from_slice(&0u32.to_le_bytes()); // symbol 0: .rsrc
        f.extend_from_slice(&3u16.to_le_bytes()); // IMAGE_REL_AMD64_ADDR32NB
    }
    f.extend_from_slice(b".rsrc\0\0\0");
    f.extend_from_slice(&0u32.to_le_bytes()); // value
    f.extend_from_slice(&1u16.to_le_bytes()); // section 1
    f.extend_from_slice(&0u16.to_le_bytes()); // type
    f.extend_from_slice(&[3, 1]); // static, one aux record
    f.extend_from_slice(&(sec.len() as u32).to_le_bytes());
    f.extend_from_slice(&(relocs.len() as u16).to_le_bytes());
    f.extend_from_slice(&[0; 12]);
    f.extend_from_slice(&4u32.to_le_bytes()); // empty string table
    f
}
