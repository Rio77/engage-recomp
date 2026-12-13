//! On-demand union helpers for syncing mods/ and cheats.txt across devices.

use crate::{invalid, is_link, remove_if_exists, sync_directory, write_atomic};
use std::{
    collections::{BTreeMap, BTreeSet},
    fs::{self, File},
    io,
    path::{Path, PathBuf},
    time::{SystemTime, UNIX_EPOCH},
};

pub const MAX_MOD_FILE_BYTES: u64 = 256 * 1024 * 1024;
pub const MAX_MODS_TOTAL_BYTES: u64 = 2 * 1024 * 1024 * 1024;
pub const MAX_MODS_FILES: usize = 20_000;
pub const MAX_CHEATS_TXT_BYTES: u64 = 4 * 1024 * 1024;
pub const MAX_CHEAT_BACKUPS: usize = 5;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LocalModItem {
    pub canonical_name: String,
    pub disk_name: String,
    pub path: PathBuf,
    pub is_dir: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CheatsMergeResult {
    pub merged: String,
    pub added_to_local: usize,
    pub added_to_cloud: usize,
    pub local_changed: bool,
    pub cloud_changed: bool,
}

fn is_windows_reserved_name(component: &str) -> bool {
    let stem = component.split('.').next().unwrap_or(component);
    let upper = stem.to_ascii_uppercase();
    matches!(
        upper.as_str(),
        "CON"
            | "PRN"
            | "AUX"
            | "NUL"
            | "COM1"
            | "COM2"
            | "COM3"
            | "COM4"
            | "COM5"
            | "COM6"
            | "COM7"
            | "COM8"
            | "COM9"
            | "LPT1"
            | "LPT2"
            | "LPT3"
            | "LPT4"
            | "LPT5"
            | "LPT6"
            | "LPT7"
            | "LPT8"
            | "LPT9"
    )
}

pub fn is_os_junk(name: &str) -> bool {
    let stripped = name.strip_prefix('.').unwrap_or(name);
    name == ".DS_Store"
        || stripped == "__MACOSX"
        || name.eq_ignore_ascii_case("Thumbs.db")
        || name.eq_ignore_ascii_case("desktop.ini")
}

pub fn canonical_mod_name(disk_name: &str) -> &str {
    disk_name.strip_prefix('.').unwrap_or(disk_name)
}

pub fn validate_rel_path(path: &str) -> io::Result<()> {
    if path.is_empty()
        || path.starts_with('/')
        || path.ends_with('/')
        || path.contains('\\')
        || path.bytes().any(|b| b < 0x20)
    {
        return Err(invalid("invalid relative mod path"));
    }
    for component in path.split('/') {
        if component.is_empty()
            || component == "."
            || component == ".."
            || component.ends_with(' ')
            || component.ends_with('.')
            || component
                .chars()
                .any(|c| matches!(c, '<' | '>' | ':' | '"' | '|' | '?' | '*'))
            || is_windows_reserved_name(component)
        {
            return Err(invalid("unsafe relative mod path component"));
        }
    }
    Ok(())
}

pub fn is_code_affecting_path(rel: &str) -> bool {
    let name = rel.rsplit('/').next().unwrap_or(rel);
    if name.eq_ignore_ascii_case("subsdk9") {
        return true;
    }
    let Some((_, ext)) = name.rsplit_once('.') else {
        return false;
    };
    matches!(
        ext.to_ascii_lowercase().as_str(),
        "ips" | "pchtxt" | "nro" | "zip"
    )
}

pub fn scan_local_mod_items(root: &Path) -> io::Result<BTreeMap<String, LocalModItem>> {
    let mut items: BTreeMap<String, LocalModItem> = BTreeMap::new();
    let mods_dir = root.join("mods");
    match fs::symlink_metadata(&mods_dir) {
        Ok(meta) if is_link(&meta) || !meta.is_dir() => {
            return Err(invalid("mods path is not a regular directory"));
        }
        Ok(_) => {}
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(items),
        Err(e) => return Err(e),
    }

    let mut children: Vec<_> = fs::read_dir(&mods_dir)?.collect::<Result<Vec<_>, _>>()?;
    children.sort_by_key(|entry| entry.file_name());
    for child in children {
        let disk_name = child
            .file_name()
            .into_string()
            .map_err(|_| invalid("non-UTF-8 mod entry name"))?;
        let path = child.path();
        let meta = fs::symlink_metadata(&path)?;
        if is_link(&meta) {
            return Err(invalid("symbolic links are not allowed inside mods"));
        }
        if is_os_junk(&disk_name) {
            continue;
        }
        if !meta.is_dir() && !meta.is_file() {
            continue;
        }
        let canonical = canonical_mod_name(&disk_name);
        validate_rel_path(canonical)?;
        let key = canonical.to_ascii_lowercase();
        let item = LocalModItem {
            canonical_name: canonical.to_owned(),
            disk_name: disk_name.clone(),
            path,
            is_dir: meta.is_dir(),
        };
        let enabled = !disk_name.starts_with('.');
        match items.get(&key) {
            // If both Foo and .Foo exist on case-sensitive Unix, prefer the active entry.
            Some(prev) if !prev.disk_name.starts_with('.') && !enabled => {}
            _ => {
                items.insert(key, item);
            }
        }
    }
    Ok(items)
}

fn validate_tree_inner(
    dir: &Path,
    prefix: &str,
    file_count: &mut usize,
    total_bytes: &mut u64,
    has_code: &mut bool,
) -> io::Result<()> {
    let mut children: Vec<_> = fs::read_dir(dir)?.collect::<Result<Vec<_>, _>>()?;
    children.sort_by_key(|entry| entry.file_name());
    for child in children {
        let name = child
            .file_name()
            .into_string()
            .map_err(|_| invalid("non-UTF-8 mod path"))?;
        let path = child.path();
        let meta = fs::symlink_metadata(&path)?;
        if is_link(&meta) {
            return Err(invalid("symbolic links are not allowed inside mods"));
        }
        if is_os_junk(&name) {
            continue;
        }
        let rel = if prefix.is_empty() {
            name
        } else {
            format!("{prefix}/{name}")
        };
        validate_rel_path(&rel)?;
        if meta.is_dir() {
            validate_tree_inner(&path, &rel, file_count, total_bytes, has_code)?;
        } else if meta.is_file() {
            *file_count += 1;
            if *file_count > MAX_MODS_FILES {
                return Err(invalid("mod file count limit exceeded"));
            }
            let size = meta.len();
            if size > MAX_MOD_FILE_BYTES {
                return Err(invalid("mod file size limit exceeded"));
            }
            *total_bytes = total_bytes
                .checked_add(size)
                .filter(|&sum| sum <= MAX_MODS_TOTAL_BYTES)
                .ok_or_else(|| invalid("mods total size limit exceeded"))?;
            if is_code_affecting_path(&rel) {
                *has_code = true;
            }
        }
    }
    Ok(())
}

pub fn validate_mod_tree(path: &Path, is_dir: bool) -> io::Result<bool> {
    let meta = fs::symlink_metadata(path)?;
    if is_link(&meta) {
        return Err(invalid("symbolic links are not allowed inside mods"));
    }
    if is_dir {
        if !meta.is_dir() {
            return Err(invalid("mod directory entry is not a directory"));
        }
        let mut count = 0usize;
        let mut total = 0u64;
        let mut has_code = false;
        validate_tree_inner(path, "", &mut count, &mut total, &mut has_code)?;
        Ok(has_code)
    } else {
        if !meta.is_file() {
            return Err(invalid("mod file entry is not a regular file"));
        }
        if meta.len() > MAX_MOD_FILE_BYTES {
            return Err(invalid("mod file size limit exceeded"));
        }
        let name = path
            .file_name()
            .and_then(|n| n.to_str())
            .ok_or_else(|| invalid("invalid mod file name"))?;
        validate_rel_path(canonical_mod_name(name))?;
        Ok(is_code_affecting_path(name))
    }
}

fn normalize_lf(text: &str) -> String {
    let mut out = text.replace("\r\n", "\n");
    if !out.is_empty() && !out.ends_with('\n') {
        out.push('\n');
    }
    out
}

fn is_cheat_header(trimmed: &str) -> bool {
    (trimmed.starts_with('[') && trimmed.ends_with(']') && trimmed.len() >= 2)
        || (trimmed.starts_with('{') && trimmed.ends_with('}') && trimmed.len() >= 2)
}

#[derive(Clone, Debug)]
struct CheatSection {
    key: String,
    block: String,
}

fn parse_cheat_sections(text: &str) -> Vec<CheatSection> {
    let norm = text.replace("\r\n", "\n");
    let mut sections = Vec::new();
    let mut current_key: Option<String> = None;
    let mut current_lines: Vec<String> = Vec::new();

    for raw in norm.lines() {
        let trimmed = raw.trim();
        if is_cheat_header(trimmed) {
            if let Some(key) = current_key.take() {
                while current_lines.last().is_some_and(|l| l.trim().is_empty()) {
                    current_lines.pop();
                }
                sections.push(CheatSection {
                    key,
                    block: current_lines.join("\n"),
                });
                current_lines.clear();
            }
            current_key = Some(trimmed.to_ascii_lowercase());
            current_lines.push(trimmed.to_owned());
        } else if current_key.is_some() {
            current_lines.push(raw.to_owned());
        }
    }
    if let Some(key) = current_key {
        while current_lines.last().is_some_and(|l| l.trim().is_empty()) {
            current_lines.pop();
        }
        sections.push(CheatSection {
            key,
            block: current_lines.join("\n"),
        });
    }
    sections
}

pub fn merge_cheats_txt(local: Option<&str>, remote: Option<&str>) -> CheatsMergeResult {
    let local_text = local.unwrap_or("");
    let remote_text = remote.unwrap_or("");
    let local_has_text = !local_text.trim().is_empty();
    let remote_has_text = !remote_text.trim().is_empty();

    if !local_has_text && !remote_has_text {
        return CheatsMergeResult {
            merged: String::new(),
            added_to_local: 0,
            added_to_cloud: 0,
            local_changed: false,
            cloud_changed: false,
        };
    }
    if !remote_has_text {
        let local_sections = parse_cheat_sections(local_text);
        let keys: BTreeSet<&str> = local_sections.iter().map(|s| s.key.as_str()).collect();
        return CheatsMergeResult {
            merged: normalize_lf(local_text),
            added_to_local: 0,
            added_to_cloud: keys.len(),
            local_changed: false,
            cloud_changed: true,
        };
    }
    if !local_has_text {
        let remote_sections = parse_cheat_sections(remote_text);
        let keys: BTreeSet<&str> = remote_sections.iter().map(|s| s.key.as_str()).collect();
        return CheatsMergeResult {
            merged: normalize_lf(remote_text),
            added_to_local: keys.len(),
            added_to_cloud: 0,
            local_changed: true,
            cloud_changed: false,
        };
    }

    let local_sections = parse_cheat_sections(local_text);
    let remote_sections = parse_cheat_sections(remote_text);

    let mut known_local: BTreeSet<String> =
        local_sections.iter().map(|s| s.key.clone()).collect();
    let known_remote: BTreeSet<String> =
        remote_sections.iter().map(|s| s.key.clone()).collect();

    let added_to_cloud = known_local
        .iter()
        .filter(|key| !known_remote.contains(*key))
        .count();

    let mut to_append = Vec::new();
    for section in remote_sections {
        if known_local.insert(section.key.clone()) {
            to_append.push(section.block);
        }
    }
    let added_to_local = to_append.len();

    let mut merged = normalize_lf(local_text);
    if !to_append.is_empty() {
        while !merged.ends_with("\n\n") {
            if !merged.ends_with('\n') {
                merged.push('\n');
            }
            merged.push('\n');
        }
        merged.push_str(&to_append.join("\n\n"));
        merged.push('\n');
    }

    CheatsMergeResult {
        merged,
        added_to_local,
        added_to_cloud,
        local_changed: added_to_local > 0,
        cloud_changed: added_to_cloud > 0,
    }
}

pub fn read_local_cheats_txt(root: &Path) -> io::Result<Option<String>> {
    let cheats_path = root.join("cheats.txt");
    match fs::symlink_metadata(&cheats_path) {
        Ok(meta) => {
            if is_link(&meta) || !meta.is_file() {
                return Err(invalid("cheats.txt is not a regular file"));
            }
            if meta.len() > MAX_CHEATS_TXT_BYTES {
                return Err(invalid("cheats.txt exceeded size limit"));
            }
            let bytes = fs::read(&cheats_path)?;
            let text = String::from_utf8(bytes)
                .map_err(|_| invalid("cheats.txt must be valid UTF-8 text"))?;
            Ok(Some(text))
        }
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(None),
        Err(e) => Err(e),
    }
}

pub fn backup_cheats_txt(state: &Path, existing: &Path) -> io::Result<()> {
    match fs::symlink_metadata(existing) {
        Ok(meta) if !is_link(&meta) && meta.is_file() => {}
        Ok(_) => return Err(invalid("cheats.txt is not a regular file")),
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(()),
        Err(e) => return Err(e),
    }
    let backups = state.join("mods-backups");
    match fs::symlink_metadata(&backups) {
        Ok(meta) if meta.is_dir() && !is_link(&meta) => {}
        Ok(_) => return Err(invalid("unsafe mods-backups directory")),
        Err(e) if e.kind() == io::ErrorKind::NotFound => fs::create_dir_all(&backups)?,
        Err(e) => return Err(e),
    }

    let bytes = fs::read(existing)?;
    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(io::Error::other)?
        .as_nanos();
    for suffix in 0..100 {
        let name = format!("{stamp}-{suffix:02}-cheats.txt");
        let dest = backups.join(&name);
        if dest.try_exists()? {
            continue;
        }
        write_atomic(&dest, &bytes)?;
        prune_cheat_backups(&backups)?;
        sync_directory(&backups)?;
        return Ok(());
    }
    Err(invalid("could not allocate a cheats backup name"))
}

fn prune_cheat_backups(backups: &Path) -> io::Result<()> {
    let mut files = Vec::new();
    for entry in fs::read_dir(backups)? {
        let entry = entry?;
        let Ok(name) = entry.file_name().into_string() else {
            continue;
        };
        if !name.ends_with("-cheats.txt") {
            continue;
        }
        let meta = fs::symlink_metadata(entry.path())?;
        if meta.is_file() && !is_link(&meta) {
            files.push((name, entry.path()));
        }
    }
    if files.len() <= MAX_CHEAT_BACKUPS {
        return Ok(());
    }
    files.sort_by(|a, b| a.0.cmp(&b.0));
    let remove_count = files.len() - MAX_CHEAT_BACKUPS;
    for (_, path) in files.into_iter().take(remove_count) {
        remove_if_exists(&path)?;
    }
    // Keep unused File import avoided; touch std::fs::File only via remove_if_exists above.
    let _ = File::open(backups).map(|_| ());
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::digest;

    struct Scratch(PathBuf);

    impl Scratch {
        fn new() -> Self {
            let mut random = [0_u8; 16];
            getrandom::fill(&mut random).unwrap();
            let path = std::env::temp_dir().join(format!("engage-mods-test-{}", digest(&random)));
            fs::create_dir(&path).unwrap();
            Self(path)
        }
    }

    impl Drop for Scratch {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    #[test]
    fn validates_paths_across_linux_and_windows() {
        assert!(validate_rel_path("Cobalt/subsdk9").is_ok());
        assert!(validate_rel_path("1-Bond-Training/romfs/data.bin").is_ok());
        assert!(validate_rel_path("Arena 100 exp/patches/main.xml").is_ok());
        assert!(validate_rel_path("Skill-Mod.zip").is_ok());

        for bad in [
            "",
            "/abs",
            "trailing/",
            "a//b",
            "a\\b",
            "../escape",
            "a/./b",
            "bad:name",
            "CON",
            "sub/nul.txt",
            "trailing ",
            "dot.",
        ] {
            assert!(validate_rel_path(bad).is_err(), "expected error for {bad:?}");
        }
    }

    #[test]
    fn matches_dot_prefixed_and_case_insensitive_mods() {
        let scratch = Scratch::new();
        let root = &scratch.0;
        let mods = root.join("mods");
        fs::create_dir_all(mods.join(".Arena 100 exp/romfs")).unwrap();
        fs::write(mods.join(".Arena 100 exp/romfs/a.xml"), b"1").unwrap();
        fs::create_dir_all(mods.join("Cobalt/atmosphere")).unwrap();
        fs::write(mods.join("Cobalt/atmosphere/subsdk9"), b"elf").unwrap();
        fs::write(mods.join("Skill-Mod.zip"), b"zip").unwrap();
        fs::write(mods.join(".DS_Store"), b"junk").unwrap();

        let scanned = scan_local_mod_items(root).unwrap();
        assert_eq!(scanned.len(), 3);
        let arena = &scanned["arena 100 exp"];
        assert_eq!(arena.canonical_name, "Arena 100 exp");
        assert_eq!(arena.disk_name, ".Arena 100 exp");
        assert!(arena.is_dir);
        assert!(scanned.contains_key("cobalt"));
        assert!(!scanned["skill-mod.zip"].is_dir);

        assert!(!validate_mod_tree(&arena.path, arena.is_dir).unwrap());
        assert!(validate_mod_tree(&scanned["cobalt"].path, true).unwrap());
        assert!(validate_mod_tree(&scanned["skill-mod.zip"].path, false).unwrap());
    }

    #[test]
    fn merges_cheats_txt_by_section_union_and_ignores_crlf_noise() {
        // 1) Local only -> upload to cloud
        let r1 = merge_cheats_txt(Some("[Gold]\n04000000 00000000 00000001\n"), None);
        assert!(r1.cloud_changed && !r1.local_changed);
        assert_eq!(r1.added_to_cloud, 1);

        // 2) Identical sections with CRLF vs LF -> no changes
        let r2 = merge_cheats_txt(
            Some("[Gold]\r\n04000000 00000000 00000001\r\n"),
            Some("[gold]\n04000000 00000000 00000001\n"),
        );
        assert!(!r2.local_changed && !r2.cloud_changed);
        assert_eq!(r2.added_to_local, 0);
        assert_eq!(r2.added_to_cloud, 0);

        // 3) Union merge appends only missing remote sections and preserves local order/comments
        let local = "# My cheats\n[Gold]\n# Infinite gold\n04000000 00000000 00000001\n\n[Shared]\n11111111\n";
        let remote = "[Shared]\n11111111\n\n[XP x2]\n22222222\n\n{Master}\n33333333\n";
        let r3 = merge_cheats_txt(Some(local), Some(remote));
        assert!(r3.local_changed && r3.cloud_changed);
        assert_eq!(r3.added_to_local, 2);
        assert_eq!(r3.added_to_cloud, 1);
        assert!(r3.merged.contains("# My cheats"));
        assert!(r3.merged.contains("[Gold]"));
        assert!(r3.merged.contains("[XP x2]\n22222222"));
        assert!(r3.merged.contains("{Master}\n33333333"));
        assert_eq!(r3.merged.matches("[Shared]").count(), 1);
    }

    #[cfg(unix)]
    #[test]
    fn rejects_symlinks_inside_mod_trees() {
        let scratch = Scratch::new();
        let root = &scratch.0;
        let mod_dir = root.join("mods/BadMod");
        fs::create_dir_all(&mod_dir).unwrap();
        std::os::unix::fs::symlink("/etc/passwd", mod_dir.join("leak.txt")).unwrap();
        assert!(validate_mod_tree(&mod_dir, true).is_err());
    }
}
