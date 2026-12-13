use crate::{invalid, is_link, parse_backup_key, sync_directory, validate_files, SaveFiles, SLOTS};
use fs2::FileExt;
use std::{
    fs::{self, File, OpenOptions},
    io::{self, Write},
    path::{Path, PathBuf},
    time::{SystemTime, UNIX_EPOCH},
};

#[derive(Debug, PartialEq, Eq)]
pub enum RestoreOutcome {
    Applied { backup: Option<PathBuf> },
}

const MAX_LOCAL_BACKUPS: usize = 15;

struct Layout {
    active: PathBuf,
    state: PathBuf,
}

fn directory(path: &Path) -> io::Result<bool> {
    match fs::symlink_metadata(path) {
        Ok(metadata) if metadata.is_dir() && !is_link(&metadata) => Ok(true),
        Ok(_) => Err(invalid("unsafe cloud save directory")),
        Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(false),
        Err(error) => Err(error),
    }
}

fn ensure_directory(path: &Path) -> io::Result<()> {
    if !directory(path)? {
        fs::create_dir(path)?;
    }
    Ok(())
}

impl Layout {
    fn open(save_parent: &Path) -> io::Result<(Self, File)> {
        ensure_directory(save_parent)?;
        let state = save_parent.join(".engage-cloud");
        ensure_directory(&state)?;
        let lock = state.join("restore.lock");
        if let Ok(metadata) = fs::symlink_metadata(&lock) {
            if !metadata.is_file() || is_link(&metadata) {
                return Err(invalid("unsafe cloud save lock"));
            }
        }
        let lock = OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .open(lock)?;
        FileExt::try_lock_exclusive(&lock)?;
        Ok((
            Self {
                active: save_parent.join("save_0"),
                state,
            },
            lock,
        ))
    }

    fn transaction(&self) -> PathBuf {
        self.state.join("restore-in-progress")
    }

    fn archive(&self, previous: &Path) -> io::Result<PathBuf> {
        let backups = self.state.join("backups");
        ensure_directory(&backups)?;
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(io::Error::other)?;
        let stamp = now.as_nanos();
        for suffix in 0..100 {
            let destination = backups.join(format!("{stamp}-{suffix:02}"));
            if destination.try_exists()? {
                continue;
            }
            fs::rename(previous, &destination)?;
            sync_directory(&backups)?;
            self.prune_backups()?;
            return Ok(destination);
        }
        Err(invalid("could not allocate a backup name"))
    }

    fn prune_backups(&self) -> io::Result<()> {
        let backups = self.state.join("backups");
        let mut entries = Vec::new();
        for entry in fs::read_dir(&backups)? {
            let entry = entry?;
            let Ok(name) = entry.file_name().into_string() else {
                continue;
            };
            let Some(key) = parse_backup_key(&name) else {
                continue;
            };
            let metadata = fs::symlink_metadata(entry.path())?;
            if metadata.is_dir() && !is_link(&metadata) {
                entries.push((key, entry.path()));
            }
        }
        if entries.len() <= MAX_LOCAL_BACKUPS {
            return Ok(());
        }
        entries.sort_by_key(|(key, _)| *key);
        let remove_count = entries.len() - MAX_LOCAL_BACKUPS;
        for (_, path) in entries.into_iter().take(remove_count) {
            for item in fs::read_dir(&path)? {
                let item = item?;
                let slot_name = item.file_name();
                let metadata = fs::symlink_metadata(item.path())?;
                if !SLOTS.iter().any(|slot| slot_name == *slot)
                    || is_link(&metadata)
                    || !metadata.is_file()
                {
                    return Err(invalid("unexpected file in local backup directory"));
                }
                fs::remove_file(item.path())?;
            }
            fs::remove_dir(&path)?;
        }
        sync_directory(&backups)?;
        Ok(())
    }

    fn recover(&self) -> io::Result<Option<PathBuf>> {
        let txn = self.transaction();
        if !directory(&txn)? {
            return Ok(None);
        }
        let previous = txn.join("previous");
        let mut backup = None;
        if directory(&previous)? {
            if directory(&self.active)? {
                backup = Some(self.archive(&previous)?);
            } else {
                fs::rename(&previous, &self.active)?;
                sync_directory(self.active.parent().unwrap())?;
            }
        }
        // Only remove the directory created by this transaction.
        let incoming = txn.join("incoming");
        if directory(&incoming)? {
            for entry in fs::read_dir(&incoming)? {
                let entry = entry?;
                if !SLOTS.iter().any(|slot| entry.file_name() == *slot)
                    || is_link(&entry.metadata()?)
                    || !entry.file_type()?.is_file()
                {
                    return Err(invalid("unexpected file in restore staging directory"));
                }
                fs::remove_file(entry.path())?;
            }
            fs::remove_dir(&incoming)?;
        }
        fs::remove_dir(&txn)?;
        sync_directory(&self.state)?;
        Ok(backup)
    }
}

/// Call before the game opens save files. Recovers an interrupted replacement.
pub fn recover(save_parent: &Path) -> io::Result<()> {
    let (layout, _lock) = Layout::open(save_parent)?;
    layout.recover()?;
    Ok(())
}

/// Replace a full profile while the guest filesystem is unmounted.
pub fn restore(save_parent: &Path, files: &SaveFiles) -> io::Result<RestoreOutcome> {
    validate_files(files)?;
    let (layout, _lock) = Layout::open(save_parent)?;
    layout.recover()?;
    let has_active = directory(&layout.active)?;
    if has_active {
        for entry in fs::read_dir(&layout.active)? {
            let entry = entry?;
            if !SLOTS.iter().any(|slot| entry.file_name() == *slot)
                || is_link(&entry.metadata()?)
                || !entry.file_type()?.is_file()
            {
                return Err(invalid("active save directory contains an unexpected file"));
            }
        }
    }
    let txn = layout.transaction();
    fs::create_dir(&txn)?;
    let incoming = txn.join("incoming");
    fs::create_dir(&incoming)?;
    for (slot, bytes) in files {
        let mut file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(incoming.join(slot))?;
        file.write_all(bytes)?;
        file.sync_all()?;
    }
    sync_directory(&incoming)?;
    sync_directory(&txn)?;
    sync_directory(&layout.state)?;
    if has_active {
        fs::rename(&layout.active, txn.join("previous"))?;
        sync_directory(&txn)?;
        sync_directory(save_parent)?;
    }
    if let Err(error) = fs::rename(incoming, &layout.active) {
        layout.recover()?;
        return Err(error);
    }
    sync_directory(save_parent)?;
    let backup = layout.recover()?;
    Ok(RestoreOutcome::Applied { backup })
}
