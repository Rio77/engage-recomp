//! Shared save snapshots and ancestry-based synchronization policy.

pub mod mods;
mod restore;

pub use restore::{recover, restore, RestoreOutcome};

use base64::{engine::general_purpose::STANDARD, Engine};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::{
    collections::{BTreeMap, BTreeSet},
    fs::{self, File},
    io::{self, Read, Write},
    path::Path,
};

pub const MAX_SAVE_BYTES: usize = 16 * 1024 * 1024;
pub const MAX_WIRE_BYTES: usize = 24 * 1024 * 1024;
pub const SLOTS: [&str; 13] = [
    "Auto", "Global", "Temporary",
    "Manual0", "Manual1", "Manual2", "Manual3", "Manual4",
    "Manual5", "Manual6", "Manual7", "Manual8", "Manual9",
];

pub type SaveFiles = BTreeMap<String, Vec<u8>>;

pub(crate) fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
}

pub(crate) fn is_link(metadata: &fs::Metadata) -> bool {
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        metadata.file_attributes() & 0x400 != 0
    }
    #[cfg(not(windows))]
    metadata.file_type().is_symlink()
}

pub(crate) fn digest(bytes: &[u8]) -> String {
    format!("{:x}", Sha256::digest(bytes))
}

pub fn write_atomic(path: &Path, bytes: &[u8]) -> io::Result<()> {
    let mut random = [0; 8];
    getrandom::fill(&mut random).map_err(|_| io::Error::other("randomness unavailable"))?;
    let temp = path.with_extension(format!("{:016x}.tmp", u64::from_ne_bytes(random)));
    let file = fs::OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(&temp)?;
    let result = (|| {
        (&file).write_all(bytes)?;
        file.sync_all()?;
        drop(file);
        fs::rename(&temp, path)
    })();
    if result.is_err() {
        let _ = fs::remove_file(&temp);
    }
    result
}

pub fn remove_if_exists(path: &Path) -> io::Result<()> {
    match fs::remove_file(path) {
        Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(()),
        result => result,
    }
}

pub(crate) fn sync_directory(path: &Path) -> io::Result<()> {
    #[cfg(unix)]
    File::open(path)?.sync_all()?;
    #[cfg(not(unix))]
    let _ = path;
    Ok(())
}

pub(crate) fn parse_backup_key(name: &str) -> Option<(u128, u8)> {
    let (stamp, suffix) = name.split_once('-')?;
    if stamp.is_empty()
        || !stamp.bytes().all(|b| b.is_ascii_digit())
        || suffix.len() != 2
        || !suffix.bytes().all(|b| b.is_ascii_digit())
    {
        return None;
    }
    Some((stamp.parse().ok()?, suffix.parse().ok()?))
}

pub fn read_committed(directory: &Path) -> io::Result<SaveFiles> {
    match fs::symlink_metadata(directory) {
        Ok(metadata) if is_link(&metadata) || !metadata.is_dir() => {
            return Err(invalid("save path is not a regular directory"));
        }
        Ok(_) => {}
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(SaveFiles::new()),
        Err(error) => return Err(error),
    }
    let mut files = SaveFiles::new();
    let mut remaining = MAX_SAVE_BYTES;
    for name in SLOTS {
        let path = directory.join(name);
        let metadata = match fs::symlink_metadata(&path) {
            Ok(metadata) => metadata,
            Err(error) if error.kind() == io::ErrorKind::NotFound => continue,
            Err(error) => return Err(error),
        };
        if is_link(&metadata) || !metadata.is_file() {
            return Err(invalid("save slot is not a regular file"));
        }
        let mut bytes = Vec::new();
        File::open(path)?
            .take(remaining as u64 + 1)
            .read_to_end(&mut bytes)?;
        remaining = remaining
            .checked_sub(bytes.len())
            .ok_or_else(|| invalid("save size limit exceeded"))?;
        files.insert(name.to_owned(), bytes);
    }
    Ok(files)
}

pub(crate) fn validate_files(files: &SaveFiles) -> io::Result<()> {
    if files.is_empty() || files.keys().any(|name| !SLOTS.contains(&name.as_str())) {
        return Err(invalid(
            "snapshot contains no save slots or an unknown slot",
        ));
    }
    if files
        .values()
        .try_fold(0usize, |total, bytes| total.checked_add(bytes.len()))
        .filter(|total| *total <= MAX_SAVE_BYTES)
        .is_none()
    {
        return Err(invalid("save size limit exceeded"));
    }
    Ok(())
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
struct Slot {
    sha256: String,
    data: String,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Revision {
    format: u8,
    id: String,
    parents: BTreeSet<String>,
    slots: BTreeMap<String, Slot>,
}

pub fn valid_id(id: &str) -> bool {
    id.len() == 64
        && id
            .bytes()
            .all(|byte| byte.is_ascii_digit() || (b'a'..=b'f').contains(&byte))
}

impl Revision {
    pub fn new(files: &SaveFiles, parents: BTreeSet<String>) -> io::Result<Self> {
        validate_files(files)?;
        if parents.len() > 32 || parents.iter().any(|id| !valid_id(id)) {
            return Err(invalid("invalid revision parents"));
        }
        let slots = files
            .iter()
            .map(|(name, bytes)| {
                (
                    name.clone(),
                    Slot {
                        sha256: digest(bytes),
                        data: STANDARD.encode(bytes),
                    },
                )
            })
            .collect();
        let mut revision = Self {
            format: 1,
            id: String::new(),
            parents,
            slots,
        };
        revision.id = revision.calculate_id()?;
        Ok(revision)
    }

    fn calculate_id(&self) -> io::Result<String> {
        let hashes: BTreeMap<_, _> = self
            .slots
            .iter()
            .map(|(name, slot)| (name, &slot.sha256))
            .collect();
        Ok(digest(&serde_json::to_vec(&(
            self.format,
            &self.parents,
            hashes,
        ))?))
    }

    pub fn id(&self) -> &str {
        &self.id
    }

    pub fn parents(&self) -> &BTreeSet<String> {
        &self.parents
    }

    pub fn files(&self) -> io::Result<SaveFiles> {
        if self.format != 1
            || !valid_id(&self.id)
            || self.parents.contains(&self.id)
            || self.parents.len() > 32
            || self.parents.iter().any(|id| !valid_id(id))
            || self.calculate_id()? != self.id
        {
            return Err(invalid("invalid save revision identity"));
        }
        let mut files = SaveFiles::new();
        for (name, slot) in &self.slots {
            let bytes = STANDARD
                .decode(&slot.data)
                .map_err(|_| invalid("invalid slot encoding"))?;
            if digest(&bytes) != slot.sha256 {
                return Err(invalid("save slot checksum mismatch"));
            }
            files.insert(name.clone(), bytes);
        }
        validate_files(&files)?;
        Ok(files)
    }

    pub fn decode(bytes: &[u8]) -> io::Result<Self> {
        if bytes.len() > MAX_WIRE_BYTES {
            return Err(invalid("download exceeded the snapshot size limit"));
        }
        let revision: Self = serde_json::from_slice(bytes)?;
        revision.files()?;
        Ok(revision)
    }

    pub fn encode(&self) -> io::Result<Vec<u8>> {
        Ok(serde_json::to_vec(self)?)
    }
}

/// Link a changed local profile to the last accepted revision on this device.
/// An empty profile can receive remote saves and never publishes a deletion.
pub fn local_revision(
    files: &SaveFiles,
    last_applied: Option<&Revision>,
) -> io::Result<Option<Revision>> {
    if files.is_empty() {
        return Ok(None);
    }
    if let Some(previous) = last_applied {
        if previous.files()? == *files {
            return Ok(Some(previous.clone()));
        }
        return Revision::new(files, BTreeSet::from([previous.id().to_owned()])).map(Some);
    }
    Revision::new(files, BTreeSet::new()).map(Some)
}

#[derive(Debug, PartialEq, Eq)]
pub enum Decision {
    Current,
    Upload,
    Download(String),
    Conflict,
    IncompleteHistory,
}

/// A local edit is represented by a revision whose parent is the last applied
/// revision. Device clocks are deliberately irrelevant to this decision.
pub fn decide(local: Option<&Revision>, remote: &[Revision]) -> Decision {
    let mut graph: BTreeMap<&str, &Revision> = remote.iter().map(|r| (r.id(), r)).collect();
    if let Some(local) = local {
        graph.insert(local.id(), local);
    }
    let parents: BTreeSet<&str> = graph
        .values()
        .flat_map(|r| r.parents.iter().map(String::as_str))
        .collect();
    if parents.iter().any(|id| !graph.contains_key(id)) {
        return Decision::IncompleteHistory;
    }
    let heads: Vec<_> = graph
        .keys()
        .copied()
        .filter(|id| !parents.contains(id))
        .collect();
    match heads.as_slice() {
        [] if graph.is_empty() => Decision::Current,
        [] => Decision::IncompleteHistory,
        [head] if local.is_some_and(|r| r.id() == *head) => {
            if remote.iter().any(|r| r.id() == *head) {
                Decision::Current
            } else {
                Decision::Upload
            }
        }
        [head] => Decision::Download((*head).to_owned()),
        _ => Decision::Conflict,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::PathBuf;

    struct Scratch(PathBuf);

    impl Scratch {
        fn new() -> Self {
            let mut random = [0_u8; 16];
            getrandom::fill(&mut random).unwrap();
            let path = std::env::temp_dir().join(format!("engage-cloud-{}", digest(&random)));
            fs::create_dir(&path).unwrap();
            Self(path)
        }
    }

    impl Drop for Scratch {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    fn profile(bytes: &[u8]) -> SaveFiles {
        BTreeMap::from([("Manual0".into(), bytes.to_vec())])
    }

    fn revision(bytes: &[u8], parent: Option<&Revision>) -> Revision {
        local_revision(&profile(bytes), parent).unwrap().unwrap()
    }

    #[test]
    fn sync_uses_ancestry_and_preserves_independent_progress() {
        let base = revision(b"base", None);
        let windows = revision(b"windows", Some(&base));
        let deck = revision(b"deck", Some(&base));
        assert_eq!(
            decide(Some(&windows), std::slice::from_ref(&base)),
            Decision::Upload
        );
        assert_eq!(
            decide(Some(&base), &[base.clone(), deck.clone()]),
            Decision::Download(deck.id().into())
        );
        assert_eq!(decide(Some(&windows), &[base, deck]), Decision::Conflict);
        assert_eq!(decide(Some(&windows), &[]), Decision::IncompleteHistory);
    }

    #[test]
    fn rejects_invalid_download_before_it_can_touch_local_saves() {
        let original = revision(b"original", None);
        assert_eq!(
            Revision::decode(&original.encode().unwrap()).unwrap(),
            original
        );
        let mut tampered = original;
        tampered.slots.get_mut("Manual0").unwrap().data = STANDARD.encode(b"tampered");
        assert!(Revision::decode(&tampered.encode().unwrap()).is_err());
        assert!(Revision::new(
            &BTreeMap::from([("../foreign".into(), vec![1])]),
            BTreeSet::new()
        )
        .is_err());
    }

    #[test]
    fn applies_download_with_backup_and_ignores_pending_writes() {
        let scratch = Scratch::new();
        let parent = &scratch.0;
        assert!(read_committed(&parent.join("save_0")).unwrap().is_empty());
        restore(parent, &profile(b"before")).unwrap();
        let active = parent.join("save_0");
        fs::write(active.join("Manual0.pending"), b"unfinished").unwrap();
        assert_eq!(read_committed(&active).unwrap(), profile(b"before"));
        // The game must finish or recover the pending write before replacing the directory.
        assert!(restore(parent, &profile(b"after")).is_err());
        fs::remove_file(active.join("Manual0.pending")).unwrap();
        let RestoreOutcome::Applied { backup } = restore(parent, &profile(b"after")).unwrap();
        assert_eq!(read_committed(&active).unwrap(), profile(b"after"));
        assert_eq!(
            read_committed(&backup.unwrap()).unwrap(),
            profile(b"before")
        );
    }

    #[test]
    fn recovers_the_original_if_interrupted_between_directory_renames() {
        let scratch = Scratch::new();
        let parent = &scratch.0;
        restore(parent, &profile(b"before")).unwrap();
        let txn = parent.join(".engage-cloud/restore-in-progress");
        fs::create_dir(&txn).unwrap();
        fs::create_dir(txn.join("incoming")).unwrap();
        fs::write(txn.join("incoming/Manual0"), b"after").unwrap();
        fs::rename(parent.join("save_0"), txn.join("previous")).unwrap();
        recover(parent).unwrap();
        assert_eq!(
            read_committed(&parent.join("save_0")).unwrap(),
            profile(b"before")
        );
        assert!(!txn.exists());
    }

    #[test]
    fn supports_all_engage_save_slots_including_manual5_to_9_and_temporary() {
        let scratch = Scratch::new();
        let parent = &scratch.0;
        let full: SaveFiles = BTreeMap::from([
            ("Auto".into(), b"auto".to_vec()),
            ("Global".into(), b"global".to_vec()),
            ("Temporary".into(), b"temp".to_vec()),
            ("Manual0".into(), b"m0".to_vec()),
            ("Manual5".into(), b"m5".to_vec()),
            ("Manual9".into(), b"m9".to_vec()),
        ]);
        restore(parent, &full).unwrap();
        let rev = Revision::new(&full, BTreeSet::new()).unwrap();
        let decoded = Revision::decode(&rev.encode().unwrap()).unwrap();
        assert_eq!(decoded.files().unwrap(), full);

        // Subsequent restore succeeds when Temporary and Manual5..9 exist in save_0.
        let updated: SaveFiles = BTreeMap::from([
            ("Manual5".into(), b"m5-next".to_vec()),
            ("Manual9".into(), b"m9-next".to_vec()),
            ("Temporary".into(), b"temp-next".to_vec()),
        ]);
        restore(parent, &updated).unwrap();
        assert_eq!(read_committed(&parent.join("save_0")).unwrap(), updated);
    }

    #[test]
    fn prunes_oldest_local_backups_past_limit() {
        let scratch = Scratch::new();
        let parent = &scratch.0;
        for i in 0..19u8 {
            restore(parent, &profile(&[i])).unwrap();
        }
        let backups_dir = parent.join(".engage-cloud/backups");
        let kept: Vec<_> = fs::read_dir(&backups_dir)
            .unwrap()
            .map(|entry| entry.unwrap().path())
            .collect();
        assert_eq!(kept.len(), 15);
        // After 19 restores (0 initial + 18 archived), backups contain slots 3..=17.
        let mut contents: Vec<u8> = kept
            .iter()
            .map(|dir| read_committed(dir).unwrap()["Manual0"][0])
            .collect();
        contents.sort();
        assert_eq!(contents, (3..18).collect::<Vec<u8>>());
    }
}
