use engage_cloud_save::{
    mods::{
        backup_cheats_txt, canonical_mod_name, is_os_junk, merge_cheats_txt,
        read_local_cheats_txt, scan_local_mod_items, validate_mod_tree, validate_rel_path,
        MAX_CHEATS_TXT_BYTES,
    },
    read_committed, recover, remove_if_exists, restore, write_atomic, Revision, SaveFiles,
};
use fs2::FileExt;
use serde::{Deserialize, Serialize};
use std::{
    collections::{BTreeMap, BTreeSet},
    env, fs, io,
    path::{Path, PathBuf},
};

mod onedrive;
use onedrive::{ModsLibraryRemote, OneDrive, RemoteModItem};

#[derive(Serialize, Deserialize)]
struct Checkpoint {
    id: String,
    content: String,
}

struct Session {
    root: PathBuf,
    state: PathBuf,
    saves: PathBuf,
    state_lock: fs::File,
}

struct RemoteRevision {
    file_id: String,
    parents: BTreeSet<String>,
}

trait Remote {
    fn list(&self) -> io::Result<BTreeMap<String, RemoteRevision>>;
    fn get(&self, id: &str, entry: &RemoteRevision) -> io::Result<Revision>;
    fn put(&self, revision: &Revision) -> io::Result<()>;
    fn archive(&self, id: &str, entry: &RemoteRevision) -> io::Result<()>;
}

fn remote_heads(remote: &BTreeMap<String, RemoteRevision>) -> Vec<String> {
    let parents: BTreeSet<&str> = remote
        .values()
        .flat_map(|rev| rev.parents.iter().map(String::as_str))
        .collect();
    remote
        .keys()
        .filter(|id| !parents.contains(id.as_str()))
        .cloned()
        .collect()
}

struct TempScratch(PathBuf);

impl TempScratch {
    fn new(parent: &Path, prefix: &str) -> io::Result<Self> {
        let mut bytes = [0_u8; 8];
        getrandom::fill(&mut bytes).map_err(|_| io::Error::other("randomness unavailable"))?;
        let path = parent.join(format!("{prefix}-{:016x}", u64::from_ne_bytes(bytes)));
        fs::create_dir(&path)?;
        Ok(Self(path))
    }
}

impl Drop for TempScratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

impl Session {
    fn open(root: PathBuf) -> io::Result<Self> {
        let state = root.join(".cloud-save");
        fs::create_dir_all(&state)?;
        let lock = fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .open(state.join("worker.lock"))?;
        FileExt::try_lock_exclusive(&lock)?;
        let saves = root.join("save");
        Ok(Self {
            root,
            state,
            saves,
            state_lock: lock,
        })
    }

    fn status(&self, message: &str) -> io::Result<()> {
        write_atomic(&self.state.join("status"), message.as_bytes())
    }

    fn mods_status(&self, message: &str) -> io::Result<()> {
        write_atomic(&self.state.join("mods-status"), message.as_bytes())
    }

    fn authorize(&self) -> io::Result<()> {
        self.status("Waiting for Microsoft sign-in in your browser.")?;
        if OneDrive::new(&self.state)?.authorize(&self.state)? {
            remove_if_exists(&self.state.join("checkpoint-onedrive.json"))?;
        }
        write_atomic(&self.state.join("onedrive-connected"), b"")?;
        self.status("Connected to OneDrive. Restart to check cloud saves.")
    }

    fn set_checkpoint(&self, revision_id: &str, files: &SaveFiles) -> io::Result<()> {
        let content = Revision::new(files, BTreeSet::new())?.id().to_owned();
        write_atomic(
            &self.state.join("checkpoint-onedrive.json"),
            &serde_json::to_vec(&Checkpoint {
                id: revision_id.to_owned(),
                content,
            })?,
        )
    }

    fn sync(&self, at_boot: bool, manual: bool) -> io::Result<()> {
        if at_boot {
            recover(&self.saves)?;
        }
        if !self.state.join("enabled").is_file() {
            return self.status("Cloud Save is off.");
        }
        if self.state.join("hold-upload").is_file() && !manual {
            return self.status("Backup restored. Choose Sync now to resume synchronization.");
        }
        let drive = OneDrive::new(&self.state)?;
        if !drive.connected() {
            remove_if_exists(&self.state.join("onedrive-connected"))?;
            return self.status("Connect OneDrive from Cloud Save first.");
        }
        write_atomic(&self.state.join("onedrive-connected"), b"")?;
        self.sync_with(&drive, at_boot, manual)
    }

    fn sync_with(&self, drive: &impl Remote, at_boot: bool, manual: bool) -> io::Result<()> {
        let remote = drive.list()?;
        let files = read_committed(&self.saves.join("save_0"))?;
        let checkpoint = match fs::read(self.state.join("checkpoint-onedrive.json")) {
            Ok(bytes) => Some(serde_json::from_slice::<Checkpoint>(&bytes)?),
            Err(error) if error.kind() == io::ErrorKind::NotFound => None,
            Err(error) => return Err(error),
        };
        let local = if files.is_empty() {
            None
        } else {
            let root_revision = Revision::new(&files, BTreeSet::new())?;
            match &checkpoint {
                Some(previous) if previous.content == root_revision.id() => {
                    Some(previous.id.clone())
                }
                _ => Some(root_revision.id().to_owned()),
            }
        };
        let candidate =
            if files.is_empty() || local.as_ref().is_some_and(|id| remote.contains_key(id)) {
                None
            } else {
                let parents = checkpoint
                    .as_ref()
                    .filter(|previous| remote.contains_key(&previous.id))
                    .map(|previous| BTreeSet::from([previous.id.clone()]))
                    .unwrap_or_default();
                Some(Revision::new(&files, parents)?)
            };
        let mut parents: BTreeSet<&str> = remote
            .values()
            .flat_map(|rev| rev.parents.iter().map(String::as_str))
            .collect();
        if let Some(candidate) = &candidate {
            parents.extend(candidate.parents().iter().map(String::as_str));
        }
        if parents.iter().any(|id| !remote.contains_key(*id)) {
            return self.status("Cloud history is incomplete. Local saves were kept.");
        }
        let mut heads: BTreeSet<&str> = remote
            .keys()
            .map(String::as_str)
            .filter(|id| !parents.contains(id))
            .collect();
        if let Some(candidate) = &candidate {
            heads.insert(candidate.id());
        }
        match heads.len() {
            0 if !remote.is_empty() => {
                self.status("Cloud history is invalid. Local saves were kept.")
            }
            0 => {
                remove_if_exists(&self.state.join("conflict"))?;
                self.status("Connected. Save in-game to create the first cloud backup.")
            }
            1 => {
                remove_if_exists(&self.state.join("conflict"))?;
                let mut outcome = "OneDrive saves are already up to date.";
                let head = *heads.first().unwrap();
                if let Some(revision) = candidate.as_ref().filter(|revision| revision.id() == head)
                {
                    if !self.state.join("enabled").is_file() {
                        return Ok(());
                    }
                    drive.put(revision)?;
                    self.set_checkpoint(revision.id(), &files)?;
                    outcome = "Uploaded new save to OneDrive.";
                } else if local.as_deref() != Some(head) {
                    if !at_boot {
                        return self.status(
                            "A newer cloud save is available. Restart the game to apply it.",
                        );
                    }
                    let entry = &remote[head];
                    let revision = drive.get(head, entry)?;
                    if revision.parents() != &entry.parents {
                        return Err(io::Error::other("cloud revision ancestry does not match"));
                    }
                    let incoming = revision.files()?;
                    if !self.state.join("enabled").is_file() {
                        return Ok(());
                    }
                    restore(&self.saves, &incoming)?;
                    self.set_checkpoint(revision.id(), &incoming)?;
                    outcome = "Downloaded newer save from OneDrive.";
                } else if !files.is_empty()
                    && checkpoint
                        .as_ref()
                        .is_none_or(|previous| previous.id != head)
                {
                    self.set_checkpoint(head, &files)?;
                }
                if manual {
                    remove_if_exists(&self.state.join("hold-upload"))?;
                }
                self.status(outcome)
            }
            _ => {
                write_atomic(&self.state.join("conflict"), b"")?;
                self.status(
                    "Cloud conflict: separate progress was found. Both copies were kept. Choose Keep local or Use cloud below.",
                )
            }
        }
    }

    fn disconnect(&self) -> io::Result<()> {
        OneDrive::new(&self.state)?.disconnect()?;
        for name in [
            "onedrive-connected",
            "checkpoint-onedrive.json",
            "conflict",
            "hold-upload",
            "resolve-cloud-requested",
            "restore-requested",
            "mods-status",
            "sync-mods",
            "checkpoint-mods-onedrive.json",
            "mods-conflict",
            "mods-resolve-cloud-requested",
            "mods-updated",
            "mods-rebuild-needed",
        ] {
            remove_if_exists(&self.state.join(name))?;
        }
        self.status("Disconnected from OneDrive.")
    }

    fn resolve_local_connected(&self) -> io::Result<()> {
        if !self.state.join("enabled").is_file() {
            return self.status("Cloud Save is off.");
        }
        let drive = OneDrive::new(&self.state)?;
        if !drive.connected() {
            remove_if_exists(&self.state.join("onedrive-connected"))?;
            return self.status("Connect OneDrive from Cloud Save first.");
        }
        write_atomic(&self.state.join("onedrive-connected"), b"")?;
        self.resolve_local(&drive)
    }

    fn resolve_local(&self, drive: &impl Remote) -> io::Result<()> {
        let files = read_committed(&self.saves.join("save_0"))?;
        if files.is_empty() {
            return Err(io::Error::other("No local saves found to upload."));
        }
        let remote = drive.list()?;
        let heads = remote_heads(&remote);
        if heads.is_empty() && !remote.is_empty() {
            return self.status("Cloud history is invalid. Local saves were kept.");
        }
        let parents = if heads.is_empty() {
            BTreeSet::new()
        } else {
            let primary = heads.last().unwrap().clone();
            for other in &heads {
                if other != &primary {
                    drive.archive(other, &remote[other])?;
                }
            }
            BTreeSet::from([primary])
        };
        let revision = Revision::new(&files, parents)?;
        drive.put(&revision)?;
        self.set_checkpoint(revision.id(), &files)?;
        remove_if_exists(&self.state.join("conflict"))?;
        remove_if_exists(&self.state.join("hold-upload"))?;
        self.status("Kept this device's save and synchronized to OneDrive.")
    }

    fn resolve_cloud_from_boot(&self) -> io::Result<()> {
        recover(&self.saves)?;
        if !self.state.join("enabled").is_file() {
            return self.status("Cloud Save is off.");
        }
        let drive = OneDrive::new(&self.state)?;
        if !drive.connected() {
            remove_if_exists(&self.state.join("onedrive-connected"))?;
            return self.status("Connect OneDrive from Cloud Save first.");
        }
        write_atomic(&self.state.join("onedrive-connected"), b"")?;
        self.resolve_cloud(&drive)
    }

    fn resolve_cloud(&self, drive: &impl Remote) -> io::Result<()> {
        recover(&self.saves)?;
        let remote = drive.list()?;
        let heads = remote_heads(&remote);
        if heads.is_empty() {
            if !remote.is_empty() {
                return self.status("Cloud history is invalid. Local saves were kept.");
            }
            remove_if_exists(&self.state.join("conflict"))?;
            return self.status("No cloud save is available on OneDrive.");
        }
        let chosen = heads.last().unwrap().clone();
        let entry = &remote[&chosen];
        let revision = drive.get(&chosen, entry)?;
        if revision.parents() != &entry.parents {
            return Err(io::Error::other("cloud revision ancestry does not match"));
        }
        let incoming = revision.files()?;
        for other in &heads {
            if other != &chosen {
                drive.archive(other, &remote[other])?;
            }
        }
        restore(&self.saves, &incoming)?;
        self.set_checkpoint(revision.id(), &incoming)?;
        remove_if_exists(&self.state.join("conflict"))?;
        remove_if_exists(&self.state.join("hold-upload"))?;
        self.status("Cloud save applied. Previous local save was backed up.")
    }

    fn restore_latest(&self) -> io::Result<bool> {
        let directory = self.saves.join(".engage-cloud/backups");
        let latest = match fs::read_dir(directory) {
            Ok(entries) => entries
                .collect::<Result<Vec<_>, _>>()?
                .into_iter()
                .filter(|entry| entry.file_type().is_ok_and(|kind| kind.is_dir()))
                .max_by_key(|entry| entry.file_name()),
            Err(error) if error.kind() == io::ErrorKind::NotFound => None,
            Err(error) => return Err(error),
        };
        if let Some(entry) = latest {
            let files = read_committed(&entry.path())?;
            write_atomic(&self.state.join("hold-upload"), b"")?;
            restore(&self.saves, &files)?;
            self.status("Local backup restored. Automatic cloud changes are paused.")?;
            Ok(true)
        } else {
            self.status("No local backup is available.")?;
            Ok(false)
        }
    }

    fn sync_mods_library(&self) -> io::Result<()> {
        if !self.state.join("enabled").is_file() {
            return self.mods_status("Enable Cloud Save first.");
        }
        let drive = OneDrive::new(&self.state)?;
        if !drive.connected() {
            remove_if_exists(&self.state.join("onedrive-connected"))?;
            return self.mods_status("Connect OneDrive first.");
        }
        write_atomic(&self.state.join("onedrive-connected"), b"")?;
        self.sync_mods_library_with(&drive)
    }

    fn sync_mods_library_with(&self, drive: &impl ModsLibraryRemote) -> io::Result<()> {
        let local_items = scan_local_mod_items(&self.root)?;
        let remote_raw = drive.list_mods()?;
        let mut remote_map: BTreeMap<String, RemoteModItem> = BTreeMap::new();
        for item in remote_raw {
            if is_os_junk(&item.name) {
                continue;
            }
            if item.name.contains('/') || validate_rel_path(canonical_mod_name(&item.name)).is_err()
            {
                continue;
            }
            let key = canonical_mod_name(&item.name).to_ascii_lowercase();
            remote_map.entry(key).or_insert(item);
        }

        let mut uploaded_mods = 0usize;
        for (key, local) in &local_items {
            if remote_map.contains_key(key) {
                continue;
            }
            validate_mod_tree(&local.path, local.is_dir)?;
            if local.is_dir {
                drive.upload_mod_dir(&local.path, &local.canonical_name)?;
            } else {
                drive.upload_mod_file(&local.path, &local.canonical_name)?;
            }
            uploaded_mods += 1;
        }

        let mut downloaded_mods = 0usize;
        let mut downloaded_code = false;
        let mods_dir = self.root.join("mods");
        for (key, remote_item) in &remote_map {
            if local_items.contains_key(key) {
                continue;
            }
            let target_name = canonical_mod_name(&remote_item.name);
            let scratch = TempScratch::new(&self.state, "mods-dl")?;
            let staged_path = scratch.0.join(target_name);
            if remote_item.is_dir {
                drive.download_mod_dir(&remote_item.name, &staged_path)?;
            } else {
                drive.download_mod_file(&remote_item.name, &staged_path)?;
            }
            let is_code = validate_mod_tree(&staged_path, remote_item.is_dir)?;
            fs::create_dir_all(&mods_dir)?;
            let dest = mods_dir.join(target_name);
            if !dest.try_exists()? {
                fs::rename(&staged_path, &dest)?;
                downloaded_mods += 1;
                if is_code {
                    downloaded_code = true;
                }
            }
        }

        let local_cheats = read_local_cheats_txt(&self.root)?;
        let remote_cheats_bytes = drive.get_cheats()?;
        let remote_cheats = match remote_cheats_bytes {
            Some(bytes) => {
                if bytes.len() as u64 > MAX_CHEATS_TXT_BYTES {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "OneDrive cheats.txt exceeded size limit",
                    ));
                }
                Some(String::from_utf8(bytes).map_err(|_| {
                    io::Error::new(
                        io::ErrorKind::InvalidData,
                        "OneDrive cheats.txt must be valid UTF-8 text",
                    )
                })?)
            }
            None => None,
        };

        let cheats_res = merge_cheats_txt(local_cheats.as_deref(), remote_cheats.as_deref());
        let cheats_path = self.root.join("cheats.txt");
        if cheats_res.local_changed {
            if local_cheats.is_some() {
                backup_cheats_txt(&self.state, &cheats_path)?;
            }
            write_atomic(&cheats_path, cheats_res.merged.as_bytes())?;
        }
        if cheats_res.cloud_changed {
            drive.put_cheats(cheats_res.merged.as_bytes())?;
        }

        if uploaded_mods == 0
            && downloaded_mods == 0
            && !cheats_res.local_changed
            && !cheats_res.cloud_changed
        {
            return self.mods_status("Mods & cheats are already up to date.");
        }

        let mut parts = Vec::new();
        if uploaded_mods > 0 {
            parts.push(format!("uploaded {uploaded_mods} mod(s)"));
        }
        if downloaded_mods > 0 {
            parts.push(format!("downloaded {downloaded_mods} mod(s)"));
        }
        if cheats_res.local_changed && cheats_res.cloud_changed {
            parts.push(format!(
                "cheats merged (+{} local, +{} cloud)",
                cheats_res.added_to_local, cheats_res.added_to_cloud
            ));
        } else if cheats_res.local_changed {
            parts.push(format!("downloaded {} cheat(s)", cheats_res.added_to_local));
        } else if cheats_res.cloud_changed {
            parts.push(format!("uploaded {} cheat(s)", cheats_res.added_to_cloud));
        }

        let mut message = format!("Mods & cheats synced: {}.", parts.join(", "));
        if downloaded_code || cheats_res.local_changed {
            message.push_str(" Close and Rebuild in F1 -> Quit to apply.");
        } else if downloaded_mods > 0 {
            message.push_str(" Restart the game to load new mods.");
        }
        self.mods_status(&message)
    }
}

fn run() -> io::Result<()> {
    let mut args = env::args_os().skip(1);
    let action = args
        .next()
        .and_then(|arg| arg.into_string().ok())
        .ok_or_else(|| io::Error::other("Cloud Save command missing"))?;
    let root = args
        .next()
        .map(PathBuf::from)
        .ok_or_else(|| io::Error::other("Data root missing"))?;
    let session = Session::open(root)?;
    let mut mods_error_handled = false;
    let result = match action.as_str() {
        "authorize" => session.authorize(),
        "disconnect" => session.disconnect(),
        "boot" => {
            if session.state.join("restore-requested").is_file() {
                remove_if_exists(&session.state.join("restore-requested"))
                    .and_then(|()| session.restore_latest().map(|_| ()))
            } else if session.state.join("resolve-cloud-requested").is_file() {
                remove_if_exists(&session.state.join("resolve-cloud-requested"))
                    .and_then(|()| session.resolve_cloud_from_boot())
            } else {
                session.sync(true, false)
            }
        }
        "push" => session.sync(false, false),
        "manual" => session.sync(false, true),
        "resolve-local" => session.resolve_local_connected(),
        "sync-mods" => {
            let res = session.sync_mods_library();
            if let Err(err) = &res {
                let _ = session.mods_status(&err.to_string());
                mods_error_handled = true;
            }
            res
        }
        _ => Err(io::Error::other("Unknown Cloud Save command")),
    };
    if let Err(error) = &result {
        if !mods_error_handled {
            let _ = session.status(&error.to_string());
        }
    }
    let _ = FileExt::unlock(&session.state_lock);
    result
}

fn main() {
    if run().is_err() {
        std::process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::RefCell;

    #[derive(Default)]
    struct MemoryDrive {
        active: RefCell<BTreeMap<String, Revision>>,
        archived: RefCell<BTreeMap<String, Revision>>,
    }

    impl Remote for MemoryDrive {
        fn list(&self) -> io::Result<BTreeMap<String, RemoteRevision>> {
            Ok(self
                .active
                .borrow()
                .iter()
                .map(|(id, revision)| {
                    (
                        id.clone(),
                        RemoteRevision {
                            file_id: id.clone(),
                            parents: revision.parents().clone(),
                        },
                    )
                })
                .collect())
        }
        fn get(&self, id: &str, _: &RemoteRevision) -> io::Result<Revision> {
            Ok(self.active.borrow()[id].clone())
        }
        fn put(&self, revision: &Revision) -> io::Result<()> {
            self.active
                .borrow_mut()
                .insert(revision.id().to_owned(), revision.clone());
            Ok(())
        }
        fn archive(&self, id: &str, _: &RemoteRevision) -> io::Result<()> {
            if let Some(rev) = self.active.borrow_mut().remove(id) {
                self.archived.borrow_mut().insert(id.to_owned(), rev);
            }
            Ok(())
        }
    }

    #[test]
    fn two_devices_sync_restore_and_keep_conflicts() -> io::Result<()> {
        let mut bytes = [0; 16];
        getrandom::fill(&mut bytes).unwrap();
        let root = env::temp_dir().join(format!(
            "engage-cloud-flow-{:032x}",
            u128::from_ne_bytes(bytes)
        ));
        fs::create_dir(&root)?;
        let result = (|| {
            let win = Session::open(root.join("windows"))?;
            let deck = Session::open(root.join("deck"))?;
            for s in [&win, &deck] {
                write_atomic(&s.state.join("enabled"), b"")?;
            }
            let win_slot = win.saves.join("save_0/Manual0");
            let deck_slot = deck.saves.join("save_0/Manual0");
            let remote = MemoryDrive::default();
            fs::create_dir_all(win_slot.parent().unwrap())?;
            fs::write(&win_slot, b"initial")?;
            win.sync_with(&remote, false, false)?;
            assert!(fs::read_to_string(win.state.join("status"))?.contains("Uploaded"));
            win.sync_with(&remote, false, true)?;
            assert!(fs::read_to_string(win.state.join("status"))?.contains("already up to date"));
            deck.sync_with(&remote, true, false)?;
            assert_eq!(fs::read(&deck_slot)?, b"initial");
            fs::write(&deck_slot, b"deck progress")?;
            deck.sync_with(&remote, false, false)?;
            // A check while the game is open must not replace its saves.
            win.sync_with(&remote, false, true)?;
            assert_eq!(fs::read(&win_slot)?, b"initial");
            win.sync_with(&remote, true, false)?;
            assert_eq!(fs::read(&win_slot)?, b"deck progress");
            fs::write(&win_slot, b"separate Windows progress")?;
            fs::write(&deck_slot, b"separate Deck progress")?;
            deck.sync_with(&remote, false, false)?;
            win.sync_with(&remote, true, false)?;
            assert!(fs::read_to_string(win.state.join("status"))?.contains("conflict"));
            assert_eq!(fs::read(&win_slot)?, b"separate Windows progress");
            assert_eq!(fs::read(&deck_slot)?, b"separate Deck progress");
            assert!(win.restore_latest()?);
            assert_eq!(fs::read(&win_slot)?, b"initial");
            assert!(win.state.join("hold-upload").is_file());
            Ok(())
        })();
        fs::remove_dir_all(root)?;
        result
    }

    #[test]
    fn conflict_resolves_with_local_or_cloud_and_archives_extra_heads() -> io::Result<()> {
        let mut bytes = [0; 16];
        getrandom::fill(&mut bytes).unwrap();
        let root = env::temp_dir().join(format!(
            "engage-cloud-resolve-{:032x}",
            u128::from_ne_bytes(bytes)
        ));
        fs::create_dir(&root)?;
        let result = (|| {
            // 1) Resolve keeping local save
            let win = Session::open(root.join("win"))?;
            let deck = Session::open(root.join("deck"))?;
            for s in [&win, &deck] {
                write_atomic(&s.state.join("enabled"), b"")?;
            }
            let win_slot = win.saves.join("save_0/Manual0");
            let deck_slot = deck.saves.join("save_0/Manual0");
            fs::create_dir_all(win_slot.parent().unwrap())?;
            fs::create_dir_all(deck_slot.parent().unwrap())?;
            let remote = MemoryDrive::default();

            fs::write(&win_slot, b"base")?;
            win.sync_with(&remote, false, false)?;
            deck.sync_with(&remote, true, false)?;
            assert_eq!(fs::read(&deck_slot)?, b"base");

            fs::write(&win_slot, b"win-branch")?;
            fs::write(&deck_slot, b"deck-branch")?;
            win.sync_with(&remote, false, false)?;
            deck.sync_with(&remote, true, false)?;
            assert!(deck.state.join("conflict").is_file());

            deck.resolve_local(&remote)?;
            assert!(!deck.state.join("conflict").is_file());
            win.sync_with(&remote, true, false)?;
            assert_eq!(fs::read(&win_slot)?, b"deck-branch");

            // 2) Create another conflict and resolve using cloud save
            fs::write(&deck_slot, b"deck-next")?;
            fs::write(&win_slot, b"win-conflict")?;
            deck.sync_with(&remote, false, false)?;
            win.sync_with(&remote, true, false)?;
            assert!(win.state.join("conflict").is_file());

            win.resolve_cloud(&remote)?;
            assert!(!win.state.join("conflict").is_file());
            assert_eq!(fs::read(&win_slot)?, b"deck-next");
            deck.sync_with(&remote, true, false)?;
            assert!(!deck.state.join("conflict").is_file());

            // 3) If two separate remote heads exist, resolving archives one without deleting it
            let files_a = BTreeMap::from([("Manual0".into(), b"head-a".to_vec())]);
            let files_b = BTreeMap::from([("Manual0".into(), b"head-b".to_vec())]);
            let rev_a = Revision::new(&files_a, BTreeSet::new())?;
            let rev_b = Revision::new(&files_b, BTreeSet::new())?;
            let two_head_remote = MemoryDrive::default();
            two_head_remote.put(&rev_a)?;
            two_head_remote.put(&rev_b)?;
            fs::write(&win_slot, b"win-merge")?;
            win.resolve_local(&two_head_remote)?;
            assert_eq!(two_head_remote.archived.borrow().len(), 1);
            let deck2 = Session::open(root.join("deck2"))?;
            write_atomic(&deck2.state.join("enabled"), b"")?;
            let deck2_slot = deck2.saves.join("save_0/Manual0");
            deck2.sync_with(&two_head_remote, true, false)?;
            assert_eq!(fs::read(&deck2_slot)?, b"win-merge");
            Ok(())
        })();
        fs::remove_dir_all(root)?;
        result
    }

    #[derive(Clone)]
    enum StoredMod {
        Dir(BTreeMap<String, Vec<u8>>),
        File(Vec<u8>),
    }

    #[derive(Default)]
    struct MemoryModsLibrary {
        mods: RefCell<BTreeMap<String, StoredMod>>,
        cheats: RefCell<Option<Vec<u8>>>,
        uploads: RefCell<usize>,
        downloads: RefCell<usize>,
    }

    fn collect_dir(base: &Path, prefix: &str, out: &mut BTreeMap<String, Vec<u8>>) -> io::Result<()> {
        for entry in fs::read_dir(base)? {
            let entry = entry?;
            let name = entry.file_name().into_string().unwrap();
            let rel = if prefix.is_empty() {
                name
            } else {
                format!("{prefix}/{name}")
            };
            if entry.file_type()?.is_dir() {
                collect_dir(&entry.path(), &rel, out)?;
            } else {
                out.insert(rel, fs::read(entry.path())?);
            }
        }
        Ok(())
    }

    impl ModsLibraryRemote for MemoryModsLibrary {
        fn list_mods(&self) -> io::Result<Vec<RemoteModItem>> {
            Ok(self
                .mods
                .borrow()
                .iter()
                .map(|(name, v)| RemoteModItem {
                    name: name.clone(),
                    is_dir: matches!(v, StoredMod::Dir(_)),
                })
                .collect())
        }
        fn upload_mod_dir(&self, local_dir: &Path, remote_name: &str) -> io::Result<()> {
            *self.uploads.borrow_mut() += 1;
            let mut tree = BTreeMap::new();
            collect_dir(local_dir, "", &mut tree)?;
            self.mods
                .borrow_mut()
                .insert(remote_name.to_owned(), StoredMod::Dir(tree));
            Ok(())
        }
        fn upload_mod_file(&self, local_file: &Path, remote_name: &str) -> io::Result<()> {
            *self.uploads.borrow_mut() += 1;
            self.mods
                .borrow_mut()
                .insert(remote_name.to_owned(), StoredMod::File(fs::read(local_file)?));
            Ok(())
        }
        fn download_mod_dir(&self, remote_name: &str, dest_dir: &Path) -> io::Result<()> {
            *self.downloads.borrow_mut() += 1;
            fs::create_dir_all(dest_dir)?;
            if let Some(StoredMod::Dir(tree)) = self.mods.borrow().get(remote_name) {
                for (rel, bytes) in tree {
                    let dst = dest_dir.join(rel);
                    fs::create_dir_all(dst.parent().unwrap())?;
                    fs::write(dst, bytes)?;
                }
            }
            Ok(())
        }
        fn download_mod_file(&self, remote_name: &str, dest_file: &Path) -> io::Result<()> {
            *self.downloads.borrow_mut() += 1;
            if let Some(StoredMod::File(bytes)) = self.mods.borrow().get(remote_name) {
                fs::write(dest_file, bytes)?;
            }
            Ok(())
        }
        fn get_cheats(&self) -> io::Result<Option<Vec<u8>>> {
            Ok(self.cheats.borrow().clone())
        }
        fn put_cheats(&self, data: &[u8]) -> io::Result<()> {
            *self.cheats.borrow_mut() = Some(data.to_vec());
            Ok(())
        }
    }

    #[test]
    fn union_mods_sync_preserves_dot_state_uploads_missing_downloads_missing_and_merges_cheats()
    -> io::Result<()> {
        let mut bytes = [0; 16];
        getrandom::fill(&mut bytes).unwrap();
        let root = env::temp_dir().join(format!(
            "engage-cloud-mods-union-{:032x}",
            u128::from_ne_bytes(bytes)
        ));
        fs::create_dir(&root)?;
        let result = (|| {
            let deck = Session::open(root.join("deck"))?;
            let win = Session::open(root.join("win"))?;
            for s in [&deck, &win] {
                write_atomic(&s.state.join("enabled"), b"")?;
            }

            // Deck starts with disabled .Arena 100 exp, active Cobalt (code mod), and [Gold] cheat.
            fs::create_dir_all(deck.root.join("mods/.Arena 100 exp/romfs"))?;
            fs::write(deck.root.join("mods/.Arena 100 exp/romfs/data.xml"), b"arena")?;
            fs::create_dir_all(deck.root.join("mods/Cobalt/atmosphere/contents/01/exefs"))?;
            fs::write(
                deck.root.join("mods/Cobalt/atmosphere/contents/01/exefs/subsdk9"),
                b"elf",
            )?;
            fs::write(deck.root.join("cheats.txt"), "[Gold]\n04000000 00000000 00000001\n")?;

            // Windows starts with CoolMod (RomFS only) + Skill-Mod.zip + [XP x2] cheat.
            fs::create_dir_all(win.root.join("mods/CoolMod/romfs"))?;
            fs::write(win.root.join("mods/CoolMod/romfs/item.bin"), b"cool")?;
            fs::write(win.root.join("mods/Skill-Mod.zip"), b"PKzip")?;
            fs::write(win.root.join("cheats.txt"), "[XP x2]\n11111111 22222222\n")?;

            let remote = MemoryModsLibrary::default();

            // 1) Deck syncs first: uploads Arena 100 exp (stripped leading dot) + Cobalt + cheats.txt
            deck.sync_mods_library_with(&remote)?;
            assert_eq!(*remote.uploads.borrow(), 2);
            assert!(remote.mods.borrow().contains_key("Arena 100 exp"));
            assert!(!remote.mods.borrow().contains_key(".Arena 100 exp"));
            assert!(remote.mods.borrow().contains_key("Cobalt"));
            assert!(deck.root.join("mods/.Arena 100 exp").is_dir());

            // 2) Windows syncs: uploads CoolMod + Skill-Mod.zip, downloads Arena 100 exp + Cobalt, merges cheats
            win.sync_mods_library_with(&remote)?;
            assert_eq!(*remote.uploads.borrow(), 4);
            assert_eq!(*remote.downloads.borrow(), 2);
            assert!(win.root.join("mods/Arena 100 exp/romfs/data.xml").is_file());
            assert!(win.root.join("mods/Cobalt/atmosphere/contents/01/exefs/subsdk9").is_file());
            let win_cheats = fs::read_to_string(win.root.join("cheats.txt"))?;
            assert!(win_cheats.contains("[XP x2]"));
            assert!(win_cheats.contains("[Gold]"));
            let win_status = fs::read_to_string(win.state.join("mods-status"))?;
            assert!(win_status.contains("Close and Rebuild in F1 -> Quit to apply."));

            // 3) Deck syncs again: skips Arena 100 exp (already exists disabled as .Arena 100 exp),
            //    downloads CoolMod + Skill-Mod.zip, merges [XP x2] into Deck cheats.txt
            deck.sync_mods_library_with(&remote)?;
            assert_eq!(*remote.downloads.borrow(), 4);
            assert!(deck.root.join("mods/.Arena 100 exp/romfs/data.xml").is_file());
            assert!(!deck.root.join("mods/Arena 100 exp").exists());
            assert!(deck.root.join("mods/CoolMod/romfs/item.bin").is_file());
            assert!(deck.root.join("mods/Skill-Mod.zip").is_file());
            let deck_cheats = fs::read_to_string(deck.root.join("cheats.txt"))?;
            assert!(deck_cheats.contains("[Gold]"));
            assert!(deck_cheats.contains("[XP x2]"));

            // 4) Subsequent syncs on either device are no-ops
            let up_now = *remote.uploads.borrow();
            let dl_now = *remote.downloads.borrow();
            deck.sync_mods_library_with(&remote)?;
            win.sync_mods_library_with(&remote)?;
            assert_eq!(*remote.uploads.borrow(), up_now);
            assert_eq!(*remote.downloads.borrow(), dl_now);
            assert_eq!(
                fs::read_to_string(win.state.join("mods-status"))?,
                "Mods & cheats are already up to date."
            );
            Ok(())
        })();
        fs::remove_dir_all(root)?;
        result
    }
}
