use crate::{Remote, RemoteRevision};
use engage_cloud_save::{
    mods::{validate_rel_path, MAX_CHEATS_TXT_BYTES},
    remove_if_exists, valid_id, write_atomic, Revision, MAX_WIRE_BYTES,
};
use serde::Deserialize;
use std::{
    collections::{BTreeMap, BTreeSet},
    env, fs,
    io::{self, BufRead, BufReader, Read, Write},
    path::{Path, PathBuf},
    process::{Command, Stdio},
    sync::mpsc,
    thread,
    time::{Duration, Instant},
};

const SCOPES: &str = "Files.ReadWrite offline_access";
const FOLDER: &str = "engage:GameSaves/Engage-Recomp/v1";
const MODS_ROOT_FOLDER: &str = "engage:GameSaves/Engage-Recomp/mods-v1";
const MODS_LIBRARY_FOLDER: &str = "engage:GameSaves/Engage-Recomp/mods-v1/library";
const MODS_CHEATS_PATH: &str = "engage:GameSaves/Engage-Recomp/mods-v1/cheats.txt";
const MAX_LIST: usize = 4 * 1024 * 1024;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RemoteModItem {
    pub name: String,
    pub is_dir: bool,
}

pub(crate) trait ModsLibraryRemote {
    fn list_mods(&self) -> io::Result<Vec<RemoteModItem>>;
    fn upload_mod_dir(&self, local_dir: &Path, remote_name: &str) -> io::Result<()>;
    fn upload_mod_file(&self, local_file: &Path, remote_name: &str) -> io::Result<()>;
    fn download_mod_dir(&self, remote_name: &str, dest_dir: &Path) -> io::Result<()>;
    fn download_mod_file(&self, remote_name: &str, dest_file: &Path) -> io::Result<()>;
    fn get_cheats(&self) -> io::Result<Option<Vec<u8>>>;
    fn put_cheats(&self, data: &[u8]) -> io::Result<()>;
}

pub struct OneDrive {
    executable: PathBuf,
    config: PathBuf,
}

fn error(message: &str) -> io::Error {
    io::Error::other(message)
}

fn validate_top_level_name(name: &str) -> io::Result<()> {
    if name.contains('/') {
        return Err(error("Invalid remote mod entry name."));
    }
    validate_rel_path(name)
}

impl OneDrive {
    pub fn new(state: &Path) -> io::Result<Self> {
        let executable = env::current_exe()?.with_file_name(if cfg!(windows) {
            "rclone.exe"
        } else {
            "rclone"
        });
        if !executable.is_file() {
            return Err(error(
                "The OneDrive helper (rclone) is missing from this build.",
            ));
        }
        let id_path = state.join("onedrive-id");
        let id = match fs::read_to_string(&id_path) {
            Ok(id) => id,
            Err(e) if e.kind() == io::ErrorKind::NotFound => {
                let mut bytes = [0_u8; 32];
                getrandom::fill(&mut bytes)
                    .map_err(|_| error("System randomness is unavailable."))?;
                let id: String = bytes.iter().map(|b| format!("{b:02x}")).collect();
                write_atomic(&id_path, id.as_bytes())?;
                id
            }
            Err(e) => return Err(e),
        };
        if !valid_id(&id) {
            return Err(error("Invalid OneDrive installation ID."));
        }
        #[cfg(windows)]
        let private = env::var_os("LOCALAPPDATA").map(PathBuf::from);
        #[cfg(not(windows))]
        let private = env::var_os("XDG_CONFIG_HOME")
            .filter(|v| !v.is_empty())
            .map(PathBuf::from)
            .or_else(|| env::var_os("HOME").map(|home| PathBuf::from(home).join(".config")));
        let directory = private
            .ok_or_else(|| error("Private account configuration directory is unavailable."))?
            .join("EngageRecomp/cloud-save");
        fs::create_dir_all(&directory)?;
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            fs::set_permissions(&directory, fs::Permissions::from_mode(0o700))?;
        }
        Ok(Self {
            executable,
            config: directory.join(format!("{id}.conf")),
        })
    }

    pub fn connected(&self) -> bool {
        self.config.is_file()
    }

    pub fn disconnect(&self) -> io::Result<()> {
        remove_if_exists(&self.config)
    }

    fn command(&self) -> Command {
        self.command_with_timeouts("5s", "12s", "1")
    }

    fn command_with_timeouts(&self, contimeout: &str, timeout: &str, retries: &str) -> Command {
        let mut cmd = Command::new(&self.executable);
        for (key, _) in env::vars_os() {
            if key
                .to_string_lossy()
                .to_ascii_uppercase()
                .starts_with("RCLONE_")
            {
                cmd.env_remove(key);
            }
        }
        cmd.arg("--config")
            .arg(&self.config)
            .args([
                "--ask-password=false",
                "--contimeout",
                contimeout,
                "--timeout",
                timeout,
                "--retries",
                retries,
                "--low-level-retries",
                retries,
            ])
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::null());
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            cmd.creation_flags(0x08000000);
        }
        cmd
    }

    pub fn authorize(&self, state: &Path) -> io::Result<bool> {
        let mut cmd = self.command();
        let mut child = cmd
            .args([
                "authorize",
                "onedrive",
                "--auth-no-open-browser",
                "--onedrive-access-scopes",
                SCOPES,
            ])
            .stderr(Stdio::piped())
            .spawn()?;
        let (send, receive) = mpsc::channel();
        let stdout = child.stdout.take().unwrap();
        let stderr = child.stderr.take().unwrap();
        for reader in [Box::new(stdout) as Box<dyn Read + Send>, Box::new(stderr)] {
            let send = send.clone();
            thread::spawn(move || {
                for line in BufReader::new(reader).lines().map_while(Result::ok) {
                    if send.send(line).is_err() {
                        break;
                    }
                }
            });
        }
        drop(send);
        let url_file = state.join("open-url");
        let deadline = Instant::now() + Duration::from_secs(180);
        let result = (|| {
            let mut token = None;
            let mut browser_ready = false;
            loop {
                if !state.join("enabled").is_file() || state.join("cancel-auth").is_file() {
                    return Err(error("OneDrive sign-in was cancelled."));
                }
                if Instant::now() >= deadline {
                    return Err(error("OneDrive sign-in timed out."));
                }
                match receive.recv_timeout(Duration::from_millis(150)) {
                    Ok(line) => {
                        if !browser_ready {
                            if let Some(url) = auth_url(&line) {
                                write_atomic(&url_file, url.as_bytes())?;
                                browser_ready = true;
                            }
                        }
                        if let Ok(json) = serde_json::from_str::<serde_json::Value>(line.trim()) {
                            if json["access_token"].as_str().is_some()
                                && json["refresh_token"].as_str().is_some()
                            {
                                token = Some(json);
                            }
                        }
                    }
                    Err(mpsc::RecvTimeoutError::Timeout) => {}
                    Err(mpsc::RecvTimeoutError::Disconnected) => break,
                }
            }
            if !child.wait()?.success() {
                return Err(error("Microsoft authorization did not complete."));
            }
            let token = token
                .ok_or_else(|| error("rclone did not return persistent OneDrive authorization."))?;
            self.install_config(&token)
        })();
        let _ = child.kill();
        let _ = child.wait();
        let _ = remove_if_exists(&url_file);
        result
    }

    fn install_config(&self, token: &serde_json::Value) -> io::Result<bool> {
        #[derive(Deserialize)]
        #[serde(rename_all = "camelCase")]
        struct DriveIdentity {
            id: String,
            drive_type: String,
        }
        let client = reqwest::blocking::Client::builder()
            .timeout(Duration::from_secs(10))
            .redirect(reqwest::redirect::Policy::none())
            .build()
            .map_err(|_| error("Could not initialize the Microsoft connection."))?;
        let response = client
            .get("https://graph.microsoft.com/v1.0/me/drive")
            .bearer_auth(token["access_token"].as_str().unwrap())
            .send()
            .map_err(|_| error("Could not verify the OneDrive account."))?;
        if !response.status().is_success() {
            return Err(error("Microsoft did not allow access to this OneDrive."));
        }
        let mut bytes = Vec::new();
        response.take(32_769).read_to_end(&mut bytes)?;
        if bytes.len() > 32_768 {
            return Err(error("Microsoft returned an oversized drive identity."));
        }
        let drive: DriveIdentity = serde_json::from_slice(&bytes)?;
        if drive.drive_type != "personal"
            || drive.id.is_empty()
            || !drive.id.bytes().all(|b| b.is_ascii_hexdigit())
        {
            return Err(error("Choose a personal Microsoft OneDrive account."));
        }
        let id = drive.id.to_ascii_lowercase();
        let changed = fs::read_to_string(&self.config).ok().is_none_or(|old| {
            !old.lines()
                .any(|line| line.strip_prefix("drive_id = ") == Some(id.as_str()))
        });
        let content = format!("[engage]\ntype = onedrive\ndrive_id = {id}\ndrive_type = personal\naccess_scopes = {SCOPES}\ntoken = {}\n",
                              serde_json::to_string(token)?);
        let pending = self.config.with_extension("pending-conf");
        // Use a user-private location and create the credential file with
        // restricted permissions before writing any bytes.
        let _ = remove_if_exists(&pending);
        let mut options = fs::OpenOptions::new();
        options.write(true).create_new(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            options.mode(0o600);
        }
        let mut file = options.open(&pending)?;
        let result = (|| {
            file.write_all(content.as_bytes())?;
            file.sync_all()?;
            drop(file);
            fs::rename(&pending, &self.config)
        })();
        if result.is_err() {
            let _ = remove_if_exists(&pending);
        }
        result.map(|()| changed)
    }

    fn read_command_status(
        &self,
        args: &[&str],
        limit: usize,
    ) -> io::Result<(std::process::ExitStatus, Vec<u8>)> {
        let mut child = self.command().args(args).spawn()?;
        let mut data = Vec::new();
        let pipe = child.stdout.take().unwrap();
        let result = pipe.take((limit + 1) as u64).read_to_end(&mut data);
        if result.is_err() || data.len() > limit {
            let _ = child.kill();
        }
        let status = child.wait()?;
        result?;
        if data.len() > limit {
            return Err(error("OneDrive response exceeded the size limit."));
        }
        Ok((status, data))
    }

    fn read_command(
        &self,
        args: &[&str],
        limit: usize,
        missing_directory_is_empty: bool,
    ) -> io::Result<Vec<u8>> {
        let (status, data) = self.read_command_status(args, limit)?;
        if missing_directory_is_empty && status.code() == Some(3) {
            return Ok(b"[]".to_vec());
        }
        if !status.success() {
            return Err(error("OneDrive request failed. Local saves were kept."));
        }
        Ok(data)
    }
}

fn auth_url(line: &str) -> Option<&str> {
    line.split_whitespace().find(|word| {
        word.starts_with("http://127.0.0.1:53682/auth?")
            && word["http://127.0.0.1:53682/auth?".len()..].starts_with("state=")
    })
}

fn format_revision_filename(id: &str, parents: &BTreeSet<String>) -> io::Result<String> {
    if parents.len() > 1 {
        return Err(error("This build cannot upload a merged revision."));
    }
    Ok(format!(
        "{id}-{}.json",
        parents.first().map(String::as_str).unwrap_or("root")
    ))
}

fn parse_filename(name: &str) -> Option<(&str, BTreeSet<String>)> {
    let (id, parent) = name.strip_suffix(".json")?.split_once('-')?;
    if !valid_id(id) || (parent != "root" && !valid_id(parent)) || id == parent {
        return None;
    }
    Some((
        id,
        if parent == "root" {
            BTreeSet::new()
        } else {
            BTreeSet::from([parent.to_owned()])
        },
    ))
}

impl OneDrive {
    fn list_revisions_in(&self, folder: &str) -> io::Result<BTreeMap<String, RemoteRevision>> {
        #[derive(Deserialize)]
        #[serde(rename_all = "PascalCase")]
        struct Entry {
            name: String,
        }
        let data = self.read_command(
            &[
                "lsjson",
                folder,
                "--files-only",
                "--no-modtime",
                "--no-mimetype",
            ],
            MAX_LIST,
            true,
        )?;
        let mut result = BTreeMap::new();
        for entry in serde_json::from_slice::<Vec<Entry>>(&data)? {
            if let Some((id, parents)) = parse_filename(&entry.name) {
                if result
                    .insert(
                        id.to_owned(),
                        RemoteRevision {
                            file_id: entry.name.clone(),
                            parents,
                        },
                    )
                    .is_some()
                {
                    return Err(error("Conflicting OneDrive revision names."));
                }
            }
        }
        Ok(result)
    }

    fn get_bytes_in(
        &self,
        folder: &str,
        id: &str,
        entry: &RemoteRevision,
        limit: usize,
    ) -> io::Result<Vec<u8>> {
        if parse_filename(&entry.file_id).map(|(parsed_id, _)| parsed_id) != Some(id) {
            return Err(error("Invalid OneDrive revision path."));
        }
        let path = format!("{folder}/{}", entry.file_id);
        self.read_command(&["cat", &path], limit, false)
    }

    fn put_bytes_in(
        &self,
        folder: &str,
        filename: &str,
        data: &[u8],
        fail_msg: &str,
    ) -> io::Result<()> {
        let path = format!("{folder}/{filename}");
        let mut child = self
            .command()
            .args(["rcat", &path, "--size", &data.len().to_string()])
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .spawn()?;
        let written = child.stdin.take().unwrap().write_all(data);
        let status = child.wait()?;
        written?;
        if !status.success() {
            return Err(error(fail_msg));
        }
        Ok(())
    }

    fn archive_in(&self, folder: &str, id: &str, entry: &RemoteRevision) -> io::Result<()> {
        if parse_filename(&entry.file_id).map(|(parsed_id, _)| parsed_id) != Some(id) {
            return Err(error("Invalid OneDrive revision path."));
        }
        let source = format!("{folder}/{}", entry.file_id);
        let destination = format!("{folder}/archived/{}", entry.file_id);
        let status = self
            .command()
            .args(["moveto", &source, &destination])
            .stdout(Stdio::null())
            .status()?;
        if !status.success() {
            return Err(error("Could not archive conflicting OneDrive revision."));
        }
        Ok(())
    }
}

impl Remote for OneDrive {
    fn list(&self) -> io::Result<BTreeMap<String, RemoteRevision>> {
        self.list_revisions_in(FOLDER)
    }

    fn get(&self, id: &str, entry: &RemoteRevision) -> io::Result<Revision> {
        let revision = Revision::decode(&self.get_bytes_in(FOLDER, id, entry, MAX_WIRE_BYTES)?)?;
        if revision.id() != id {
            return Err(error("OneDrive revision failed its identity check."));
        }
        Ok(revision)
    }

    fn put(&self, revision: &Revision) -> io::Result<()> {
        let filename = format_revision_filename(revision.id(), revision.parents())?;
        let data = revision.encode()?;
        self.put_bytes_in(
            FOLDER,
            &filename,
            &data,
            "OneDrive upload failed. Local saves were kept.",
        )
    }

    fn archive(&self, id: &str, entry: &RemoteRevision) -> io::Result<()> {
        self.archive_in(FOLDER, id, entry)
    }
}

impl ModsLibraryRemote for OneDrive {
    fn list_mods(&self) -> io::Result<Vec<RemoteModItem>> {
        #[derive(Deserialize)]
        #[serde(rename_all = "PascalCase")]
        struct Entry {
            name: String,
            is_dir: bool,
        }
        let data = self.read_command(
            &["lsjson", MODS_LIBRARY_FOLDER, "--no-modtime", "--no-mimetype"],
            MAX_LIST,
            true,
        )?;
        let entries: Vec<Entry> = serde_json::from_slice(&data)?;
        Ok(entries
            .into_iter()
            .map(|e| RemoteModItem {
                name: e.name,
                is_dir: e.is_dir,
            })
            .collect())
    }

    fn upload_mod_dir(&self, local_dir: &Path, remote_name: &str) -> io::Result<()> {
        validate_top_level_name(remote_name)?;
        let dest = format!("{MODS_LIBRARY_FOLDER}/{remote_name}");
        let status = self
            .command_with_timeouts("10s", "120s", "2")
            .arg("copy")
            .arg(local_dir)
            .arg(&dest)
            .args([
                "--transfers",
                "8",
                "--checkers",
                "8",
                "--exclude",
                ".DS_Store",
                "--exclude",
                "Thumbs.db",
                "--exclude",
                "desktop.ini",
                "--exclude",
                "__MACOSX/**",
            ])
            .stdout(Stdio::null())
            .status()?;
        if !status.success() {
            return Err(error("OneDrive mod folder upload failed. Local mods were kept."));
        }
        Ok(())
    }

    fn upload_mod_file(&self, local_file: &Path, remote_name: &str) -> io::Result<()> {
        validate_top_level_name(remote_name)?;
        let dest = format!("{MODS_LIBRARY_FOLDER}/{remote_name}");
        let status = self
            .command_with_timeouts("10s", "120s", "2")
            .arg("copyto")
            .arg(local_file)
            .arg(&dest)
            .stdout(Stdio::null())
            .status()?;
        if !status.success() {
            return Err(error("OneDrive mod file upload failed. Local mods were kept."));
        }
        Ok(())
    }

    fn download_mod_dir(&self, remote_name: &str, dest_dir: &Path) -> io::Result<()> {
        validate_top_level_name(remote_name)?;
        fs::create_dir_all(dest_dir)?;
        let src = format!("{MODS_LIBRARY_FOLDER}/{remote_name}");
        let status = self
            .command_with_timeouts("10s", "120s", "2")
            .args(["copy", &src])
            .arg(dest_dir)
            .args(["--transfers", "8", "--checkers", "8"])
            .stdout(Stdio::null())
            .status()?;
        if !status.success() {
            return Err(error("OneDrive mod folder download failed. Local mods were kept."));
        }
        Ok(())
    }

    fn download_mod_file(&self, remote_name: &str, dest_file: &Path) -> io::Result<()> {
        validate_top_level_name(remote_name)?;
        let src = format!("{MODS_LIBRARY_FOLDER}/{remote_name}");
        let status = self
            .command_with_timeouts("10s", "120s", "2")
            .args(["copyto", &src])
            .arg(dest_file)
            .stdout(Stdio::null())
            .status()?;
        if !status.success() {
            return Err(error("OneDrive mod file download failed. Local mods were kept."));
        }
        Ok(())
    }

    fn get_cheats(&self) -> io::Result<Option<Vec<u8>>> {
        let (status, data) =
            self.read_command_status(&["cat", MODS_CHEATS_PATH], MAX_CHEATS_TXT_BYTES as usize)?;
        if matches!(status.code(), Some(3) | Some(4)) {
            return Ok(None);
        }
        if !status.success() {
            return Err(error("OneDrive cheats.txt download failed. Local cheats were kept."));
        }
        Ok(Some(data))
    }

    fn put_cheats(&self, data: &[u8]) -> io::Result<()> {
        self.put_bytes_in(
            MODS_ROOT_FOLDER,
            "cheats.txt",
            data,
            "OneDrive cheats.txt upload failed. Local cheats were kept.",
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn only_the_fixed_loopback_redirect_and_valid_revision_paths_are_accepted() {
        assert_eq!(
            auth_url("NOTICE: http://127.0.0.1:53682/auth?state=abc"),
            Some("http://127.0.0.1:53682/auth?state=abc")
        );
        assert!(auth_url("http://127.0.0.1:1234/auth?state=abc").is_none());
        let id = "a".repeat(64);
        let parent = "b".repeat(64);
        assert!(parse_filename(&format!("{id}-{parent}.json")).is_some());
        assert!(parse_filename(&format!("{id}-../elsewhere.json")).is_none());
    }
}
