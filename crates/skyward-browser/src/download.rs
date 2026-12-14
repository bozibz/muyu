//! Getting the runtime payload onto the device: the plugin manifest, the
//! mirror list, and a resumable, retried, verified download.
//!
//! The transport is a trait rather than a dependency. `skyward-net` already
//! owns the workspace's HTTP stack (a `ureq` agent with its own timeouts and
//! range handling), and a second client here would mean a second TLS stack
//! and a second set of failure modes for the same 41 MB; the recovery binary
//! already links that one. [`Transport`] is the three things a client has to
//! do, and `docs/browser.md` shows the adapter over `skyward_net`. It also
//! keeps this crate's tests free of the network.
//!
//! This is a deliberately separate implementation of what
//! `crates/skyward-net/src/download.rs` does, not a reuse of it: that module
//! is shaped around firmware images and its own `Progress`/`Failed` types,
//! and it belongs to another crate. Once the browser is wired into skyward,
//! the two should merge — the retry ladder and the `.part` convention here
//! are the same, so the merge is a deletion, not a rewrite.

use std::fs::{self, File, OpenOptions};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use anyhow::{Context, Result, bail, ensure};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

/// Where the plugin manifest is read from, before any mirror is tried.
pub const MANIFEST_URL: &str =
    "https://raw.githubusercontent.com/AERA-Plugins/browser/main/plugin.json";

/// The mirror prefixes, in the order they were measured to work on the
/// device: `gh-proxy.org` was fastest, `ghfast.top` did not answer at all,
/// and the rest sit in between. A prefix is put in front of the whole
/// upstream URL, scheme included.
pub const MIRRORS: [&str; 4] = [
    "https://gh-proxy.org/",
    "https://ghfast.top/",
    "https://ghproxy.net/",
    "https://gh-proxy.com/",
];

/// The first attempt on a fresh mirror gets this long before the next one is
/// tried; mirrors that answered before get more.
pub const FIRST_TIMEOUT: Duration = Duration::from_secs(45);
/// Attempts over one URL before the next mirror.
pub const ATTEMPTS: u32 = 4;

/// The plugin manifest, as published for `AERA-Plugins/browser`.
#[derive(Clone, Debug, Deserialize, Serialize)]
pub struct Manifest {
    #[serde(default)]
    pub schema: u32,
    #[serde(default)]
    pub id: String,
    pub version: String,
    #[serde(default)]
    pub kind: String,
    /// The payload's file name inside the release, `runtime.xz` for 1.5.6.
    pub payload: String,
    pub payload_size: u64,
    pub payload_sha256: String,
    pub expanded_size: u64,
    pub expanded_sha256: String,
    pub member_count: u32,
    #[serde(default)]
    pub permissions: Vec<String>,
}

impl Manifest {
    pub fn parse(bytes: &[u8]) -> Result<Manifest> {
        let manifest: Manifest = serde_json::from_slice(bytes).context("reading the manifest")?;
        ensure!(!manifest.version.is_empty(), "the manifest has no version");
        ensure!(!manifest.payload.is_empty(), "the manifest has no payload name");
        ensure!(manifest.member_count > 0, "the manifest has no members");
        ensure!(
            manifest.payload_sha256.len() == 64 && manifest.expanded_sha256.len() == 64,
            "the manifest's hashes are not sha256"
        );
        Ok(manifest)
    }

    /// Where the payload is downloaded from, upstream first.
    pub fn urls(&self, base: &str) -> Vec<String> {
        let upstream = format!("{}/releases/download/v{}/{}", base.trim_end_matches('/'), self.version, self.payload);
        let mut urls = Vec::with_capacity(MIRRORS.len() + 1);
        urls.push(upstream.clone());
        for mirror in MIRRORS {
            urls.push(format!("{mirror}{upstream}"));
        }
        urls
    }

    /// What an install of this payload must produce.
    pub fn expectations(&self) -> crate::runtime::Expectations {
        crate::runtime::Expectations {
            version: self.version.clone(),
            expanded_sha256: self.expanded_sha256.to_ascii_lowercase(),
            expanded_size: self.expanded_size,
            entries: self.member_count,
        }
    }
}

/// The three things the download needs from an HTTP client, so that it can
/// use the one skyward already has.
pub trait Transport {
    /// Read `url` from `offset` to the end into `sink`, reporting the number
    /// of bytes written so far in total (`offset` included). Returning
    /// `Ok(())` means the whole remainder was written.
    fn get_into(
        &self,
        url: &str,
        offset: u64,
        sink: &mut dyn Write,
        progress: &mut dyn FnMut(u64),
    ) -> Result<()>;

    /// Read at most `limit` bytes of `url` from the start, for the manifest.
    fn get_small(&self, url: &str, limit: usize) -> Result<Vec<u8>>;
}

/// How a download went.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Progress {
    /// Bytes on disk, including what a resumed attempt kept.
    pub done: u64,
    /// Bytes the manifest says the payload has; 0 if it did not say.
    pub total: u64,
    /// Which URL is being tried, as an index into the list given.
    pub attempt: usize,
    /// The last failure, kept so a caller can show why it gave up.
    pub last_error: Option<String>,
}

impl Progress {
    pub fn percent(&self) -> u8 {
        match self.total {
            0 => 0,
            total => ((self.done.min(total) * 100) / total).min(100) as u8,
        }
    }

    pub fn megabytes(&self) -> (f32, f32) {
        (self.done as f32 / (1024.0 * 1024.0), self.total as f32 / (1024.0 * 1024.0))
    }
}

/// Where a download writes: `<dir>/<name>.part` while it runs, `<dir>/<name>`
/// once it is whole. The `.part` name is what makes a second attempt resume.
pub fn part_path(dest: &Path) -> PathBuf {
    let mut name = dest.file_name().unwrap_or_default().to_os_string();
    name.push(".part");
    dest.with_file_name(name)
}

/// Fetch `url` to `dest`, resuming a `.part` left by an earlier run, trying
/// each mirror in turn, and only keeping the file once its sha256 is right.
///
/// `stop` is polled between attempts; returning true abandons the download
/// and leaves the `.part` where it is, so the next run resumes.
pub fn fetch(
    transport: &dyn Transport,
    urls: &[String],
    dest: &Path,
    expected_sha256: &str,
    expected_size: u64,
    stop: &mut dyn FnMut() -> bool,
    progress: &mut dyn FnMut(&Progress),
) -> Result<u64> {
    ensure!(!urls.is_empty(), "no URL to download from");
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent).with_context(|| format!("creating {}", parent.display()))?;
    }
    let part = part_path(dest);
    let mut state = Progress { total: expected_size, ..Progress::default() };

    for (index, url) in urls.iter().enumerate() {
        if stop() {
            bail!("the download was stopped");
        }
        state.attempt = index;
        state.done = fs::metadata(&part).map(|m| m.len()).unwrap_or(0);
        if state.done > expected_size {
            // Not a prefix of what is wanted; start over rather than append.
            let _ = fs::remove_file(&part);
            state.done = 0;
        }
        if expected_size > 0 && state.done == expected_size {
            if verify_file(&part, expected_sha256)? {
                fs::rename(&part, dest)?;
                return Ok(state.done);
            }
            let _ = fs::remove_file(&part);
            state.done = 0;
        }

        for attempt in 0..ATTEMPTS {
            let offset = state.done;
            let outcome = append_from(transport, url, &part, offset, &mut state, progress);
            match outcome {
                Ok(()) => {
                    if expected_size > 0 && state.done != expected_size {
                        state.last_error =
                            Some(format!("{url}: {} of {expected_size} bytes", state.done));
                        continue;
                    }
                    if verify_file(&part, expected_sha256)? {
                        fs::rename(&part, dest)?;
                        return Ok(state.done);
                    }
                    state.last_error = Some(format!("{url}: the payload does not match its hash"));
                    let _ = fs::remove_file(&part);
                    state.done = 0;
                    // A hash mismatch is not a stall; another mirror may have
                    // a whole copy.
                    break;
                }
                Err(error) => {
                    state.last_error = Some(format!("{url}: {error:#}"));
                    // A failed attempt may have written some bytes; keep them
                    // and resume from there next time.
                    state.done = fs::metadata(&part).map(|m| m.len()).unwrap_or(0);
                    if stop() {
                        bail!("the download was stopped");
                    }
                    // Back off a little between attempts on the same URL.
                    std::thread::sleep(Duration::from_millis(500 * (attempt as u64 + 1)));
                }
            }
        }
    }
    bail!(
        "could not download {}: {}",
        dest.display(),
        state.last_error.unwrap_or_else(|| "no mirror answered".into())
    )
}

fn append_from(
    transport: &dyn Transport,
    url: &str,
    part: &Path,
    offset: u64,
    state: &mut Progress,
    progress: &mut dyn FnMut(&Progress),
) -> Result<()> {
    let mut file = OpenOptions::new()
        .create(true)
        .append(true)
        .open(part)
        .with_context(|| format!("opening {}", part.display()))?;
    let mut written = offset;
    let mut reported = Instant::now();
    let mut sink = Sink { file: &mut file, written: &mut written };
    let mut report = |bytes: u64| {
        state.done = bytes;
        // Ten updates a second is plenty for a progress bar and keeps the
        // caller's callback off the download's critical path.
        if reported.elapsed() >= Duration::from_millis(100) {
            reported = Instant::now();
            progress(state);
        }
    };
    report(offset);
    transport.get_into(url, offset, &mut sink, &mut report)?;
    file.sync_all().ok();
    state.done = written;
    progress(state);
    Ok(())
}

/// A writer that counts what has been written, so the callback sees a total
/// that includes the bytes a resumed attempt started from.
struct Sink<'a> {
    file: &'a mut File,
    written: &'a mut u64,
}

impl Write for Sink<'_> {
    fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
        let n = self.file.write(buf)?;
        *self.written += n as u64;
        Ok(n)
    }

    fn flush(&mut self) -> std::io::Result<()> {
        self.file.flush()
    }
}

/// Whether `path` hashes to `expected`, in one pass with a 1 MiB buffer.
pub fn verify_file(path: &Path, expected_sha256: &str) -> Result<bool> {
    let mut file = File::open(path).with_context(|| format!("opening {}", path.display()))?;
    let mut sha = Sha256::new();
    let mut buffer = vec![0u8; 1 << 20];
    loop {
        let read = file.read(&mut buffer)?;
        if read == 0 {
            break;
        }
        sha.update(&buffer[..read]);
    }
    let got = hex::encode(sha.finalize());
    Ok(got.eq_ignore_ascii_case(expected_sha256))
}

/// Read the manifest, trying the raw URL and then the mirrors. Small enough
/// to keep in memory.
pub fn fetch_manifest(transport: &dyn Transport) -> Result<Manifest> {
    let mut last = None;
    for url in std::iter::once(MANIFEST_URL.to_owned())
        .chain(MIRRORS.iter().map(|m| format!("{m}{MANIFEST_URL}")))
    {
        match transport.get_small(&url, 1 << 20) {
            Ok(bytes) => match Manifest::parse(&bytes) {
                Ok(manifest) => return Ok(manifest),
                Err(error) => last = Some(format!("{url}: {error:#}")),
            },
            Err(error) => last = Some(format!("{url}: {error:#}")),
        }
    }
    bail!("could not read the plugin manifest: {}", last.unwrap_or_default())
}

/// A transport over an in-memory copy of the payloads, for tests and for the
/// "the file is already on the card" path.
pub struct Memory {
    pub files: std::collections::HashMap<String, Vec<u8>>,
}

impl Transport for Memory {
    fn get_into(
        &self,
        url: &str,
        offset: u64,
        sink: &mut dyn Write,
        progress: &mut dyn FnMut(u64),
    ) -> Result<()> {
        let body = self.files.get(url).with_context(|| format!("no such URL: {url}"))?;
        let from = (offset as usize).min(body.len());
        for chunk in body[from..].chunks(64 * 1024) {
            sink.write_all(chunk)?;
            progress(offset + (chunk.as_ptr() as usize - body[from..].as_ptr() as usize) as u64 + chunk.len() as u64);
        }
        Ok(())
    }

    fn get_small(&self, url: &str, limit: usize) -> Result<Vec<u8>> {
        let body = self.files.get(url).with_context(|| format!("no such URL: {url}"))?;
        ensure!(body.len() <= limit, "{url} is longer than {limit} bytes");
        Ok(body.clone())
    }
}

/// Fill `file` from `source` at `offset`, the operation a resume needs; kept
/// here rather than in a transport so a caller can hand in a plain stdin or a
/// file on the card.
pub fn copy_from(source: &mut dyn Read, file: &mut File, offset: u64) -> Result<u64> {
    file.seek(SeekFrom::Start(offset))?;
    Ok(std::io::copy(source, file)?)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn manifest_json() -> Vec<u8> {
        br#"{
          "schema": 1, "id": "browser", "version": "1.5.6", "type": "browser-runtime",
          "entry": "browser", "min_host_api": 1,
          "payload": "runtime.xz", "payload_size": 40963812,
          "payload_sha256": "009a7c1391d0af9bc15082545c6dd0269ea47fc476f5e672bb7680cd63fb0a29",
          "expanded_size": 210809085,
          "expanded_sha256": "dca7711d64a7ed34634afffa00395fd7b2436b5492f81879fe72c0cabbbae974",
          "member_count": 445,
          "permissions": ["network", "display"]
        }"#
        .to_vec()
    }

    #[test]
    fn reads_the_published_manifest() {
        let manifest = Manifest::parse(&manifest_json()).unwrap();
        assert_eq!(manifest.version, "1.5.6");
        assert_eq!(manifest.payload_size, 40_963_812);
        assert_eq!(manifest.member_count, 445);
        let expect = manifest.expectations();
        assert_eq!(expect.entries, 445);
        assert_eq!(expect.expanded_size, 210_809_085);
        assert!(expect.expanded_sha256.ends_with("bbae974"));

        let urls = manifest.urls("https://github.com/AERA-Plugins/browser");
        assert_eq!(
            urls[0],
            "https://github.com/AERA-Plugins/browser/releases/download/v1.5.6/runtime.xz"
        );
        assert_eq!(
            urls[1],
            "https://gh-proxy.org/https://github.com/AERA-Plugins/browser/releases/download/v1.5.6/runtime.xz"
        );
        assert_eq!(urls.len(), MIRRORS.len() + 1);
    }

    #[test]
    fn refuses_a_broken_manifest() {
        assert!(Manifest::parse(b"{}").is_err());
        let mut bad = manifest_json();
        let text = String::from_utf8_lossy(&bad).replace("\"member_count\": 445", "\"member_count\": 0");
        bad = text.into_bytes();
        assert!(Manifest::parse(&bad).is_err());
    }

    #[test]
    fn downloads_and_resumes() {
        let body: Vec<u8> = (0..200_000u32).map(|i| (i % 251) as u8).collect();
        let hash = hex::encode(Sha256::digest(&body));
        let url = "https://example.com/runtime.xz".to_owned();
        let mut memory = Memory { files: Default::default() };
        memory.files.insert(url.clone(), body.clone());

        let dir = tempfile::tempdir().unwrap();
        let dest = dir.path().join("runtime.xz");
        let mut seen = Vec::new();
        let size = fetch(
            &memory,
            std::slice::from_ref(&url),
            &dest,
            &hash,
            body.len() as u64,
            &mut || false,
            &mut |p| seen.push(p.done),
        )
        .unwrap();
        assert_eq!(size, body.len() as u64);
        assert_eq!(fs::read(&dest).unwrap(), body);
        assert!(!part_path(&dest).exists());
        assert!(!seen.is_empty());

        // A `.part` with the first half is resumed, not restarted.
        let dest = dir.path().join("second.xz");
        let part = part_path(&dest);
        fs::write(&part, &body[..100_000]).unwrap();
        let size = fetch(&memory, &[url], &dest, &hash, body.len() as u64, &mut || false, &mut |_| {})
            .unwrap();
        assert_eq!(size, body.len() as u64);
        assert_eq!(fs::read(&dest).unwrap(), body);
    }

    #[test]
    fn a_wrong_hash_is_not_kept() {
        let body = b"payload".to_vec();
        let url = "https://example.com/x".to_owned();
        let mut memory = Memory { files: Default::default() };
        memory.files.insert(url.clone(), body);
        let dir = tempfile::tempdir().unwrap();
        let dest = dir.path().join("x");
        let error = fetch(
            &memory,
            &[url],
            &dest,
            &"00".repeat(32),
            7,
            &mut || false,
            &mut |_| {},
        )
        .unwrap_err()
        .to_string();
        assert!(error.contains("hash"), "{error}");
        assert!(!dest.exists());
    }

    #[test]
    fn stopping_leaves_the_part_alone() {
        let body = vec![7u8; 10_000];
        let url = "https://example.com/x".to_owned();
        let mut memory = Memory { files: Default::default() };
        memory.files.insert(url.clone(), body);
        let dir = tempfile::tempdir().unwrap();
        let dest = dir.path().join("x");
        let error = fetch(&memory, &[url], &dest, &"00".repeat(32), 10_000, &mut || true, &mut |_| {})
            .unwrap_err()
            .to_string();
        assert!(error.contains("stopped"), "{error}");
    }
}
