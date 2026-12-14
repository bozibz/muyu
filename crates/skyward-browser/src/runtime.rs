//! The browser runtime payload: the AERAWEB1 container, its zstd-wrapped
//! form, and the install that turns either into a `rootfs/` the jail can
//! chroot into.
//!
//! # The container
//!
//! ```text
//! "AERAWEB1" | u32 entry count
//! entry:  u16 name_len | u16 mode | u64 data_len | name | pad | data
//! ```
//!
//! with `mode` 0 for a symbolic link (its data is the target), 0o644 or 0o755
//! for a file. Two details are easy to get wrong and both are tested against
//! the real 445-entry payload:
//!
//! * `pad` aligns the *start of the data* to a four-byte boundary counted
//!   from the start of the container — not from the start of the entry. The
//!   packer does this because the ARM64 BCJ filter it compresses with needs
//!   instruction-aligned input. The next entry's header therefore starts at
//!   whatever offset the data ended at, with no padding after it.
//! * A link target is stored **relative to the root**, not to the link's own
//!   directory (`usr/lib/libc.musl-aarch64.so.1` stores
//!   `lib/ld-musl-aarch64.so.1`). It is written out as an absolute link
//!   inside the jail, which is what the loader inside expects.
//!
//! Both contradict the prose in the design note (§5.2 gives the pad formula
//! as if the entry were four-aligned, and says targets carry a leading `/`);
//! the parser here follows the payload and `pack.py`, and the test against
//! `runtime.bin` proves the reading is closed — 445 entries, 210,809,085
//! bytes consumed, no trailing bytes.

use std::collections::HashSet;
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufReader, Read, Write};
use std::path::{Component, Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use anyhow::{Context, Result, bail, ensure};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

/// The container magic, and the first eight bytes of the expanded payload.
pub const MAGIC: &[u8; 8] = b"AERAWEB1";
/// Magic plus the entry count.
pub const HEADER_BYTES: u64 = 12;
/// `pack.py` refuses more members than this.
pub const MAX_ENTRIES: u32 = 4096;
/// `pack.py` refuses a name this long or longer.
pub const MAX_NAME: usize = 240;
/// `pack.py` refuses a member this large.
pub const MAX_FILE: u64 = 128 << 20;
/// `pack.py` refuses a payload expanded past this.
pub const MAX_EXPANDED: u64 = 256 << 20;
/// A zstd frame, little endian: `zstd -19 runtime.bin` starts with this.
pub const ZSTD_MAGIC: [u8; 4] = [0x28, 0xb5, 0x2f, 0xfd];
/// A link target longer than this is not a path this runtime contains.
const MAX_LINK_TARGET: u64 = 4096;

/// The file the install leaves beside `rootfs/`.
pub const STAMP: &str = "stamp.json";
/// The directory the jail chroots into.
pub const ROOTFS: &str = "rootfs";
/// Where an install is assembled before it is renamed into place.
pub const ROOTFS_TMP: &str = "rootfs.tmp";
/// Room an install needs: 240,715,697 bytes expanded, plus the payload while
/// it is being unpacked, plus slack. The design's 512 MB.
pub const INSTALL_BYTES: u64 = 512 << 20;
/// The install layout's own version, so a future format can be told apart.
pub const STAMP_SCHEMA: u32 = 1;

/// How the payload on disk is packed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Container {
    /// The payload itself, starting with `AERAWEB1`.
    Raw,
    /// A zstd frame whose contents are the payload — what `tools/aera-repack`
    /// produces, because the bundled liblzma cannot decode the ARM64 BCJ
    /// filter the official `runtime.xz` is compressed with.
    Zstd,
}

/// Whether `path` holds a raw or a zstd-wrapped payload, from its first bytes.
pub fn sniff(path: &Path) -> Result<Container> {
    let mut head = [0u8; 8];
    let mut file = File::open(path).with_context(|| format!("opening {}", path.display()))?;
    let got = read_up_to(&mut file, &mut head)?;
    if got >= 8 && &head[..8] == MAGIC {
        return Ok(Container::Raw);
    }
    if got >= 4 && head[..4] == ZSTD_MAGIC {
        return Ok(Container::Zstd);
    }
    bail!("{} is neither an AERAWEB1 payload nor a zstd frame", path.display())
}

/// The payload's bytes, decompressed if they were zstd-wrapped but not yet
/// parsed: AERAWEB1 either way.
pub fn open(path: &Path) -> Result<Box<dyn Read + Send>> {
    match sniff(path)? {
        Container::Raw => {
            let file = File::open(path).with_context(|| format!("opening {}", path.display()))?;
            Ok(Box::new(BufReader::with_capacity(1 << 20, file)))
        }
        Container::Zstd => {
            let file = File::open(path).with_context(|| format!("opening {}", path.display()))?;
            let decoder = zstd::stream::read::Decoder::with_buffer(BufReader::with_capacity(
                1 << 20,
                file,
            ))
            .with_context(|| format!("reading the zstd frame in {}", path.display()))?;
            Ok(Box::new(BufReader::with_capacity(1 << 20, decoder)))
        }
    }
}

fn read_up_to<R: Read>(reader: &mut R, buf: &mut [u8]) -> io::Result<usize> {
    let mut filled = 0;
    while filled < buf.len() {
        match reader.read(&mut buf[filled..]) {
            Ok(0) => break,
            Ok(n) => filled += n,
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => return Err(e),
        }
    }
    Ok(filled)
}

/// What a walk over the container saw.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Summary {
    pub entries: u32,
    pub files: u32,
    pub symlinks: u32,
    /// The sum of every member's `data_len`: 210,789,110 for the 1.5.6
    /// runtime, and the number the design's "total data" refers to.
    pub data_bytes: u64,
    /// The whole expanded container, header and names included:
    /// 210,809,085, the `expanded_size` of the manifest.
    pub expanded_bytes: u64,
    /// sha256 of the expanded container, lowercase hex: the
    /// `expanded_sha256` of the manifest.
    pub sha256: String,
}

/// Read the container and check it is well formed, without writing anything.
pub fn verify(path: &Path) -> Result<Summary> {
    let mut reader = open(path)?;
    walk(&mut reader, None, false)
}

/// Unpack the container into `dest`, which must not exist yet.
pub fn expand(path: &Path, dest: &Path) -> Result<Summary> {
    ensure!(!dest.exists(), "{} already exists", dest.display());
    fs::create_dir_all(dest).with_context(|| format!("creating {}", dest.display()))?;
    let mut reader = open(path)?;
    walk(&mut reader, Some(dest), false)
}

/// A path an entry names: relative, no `..`, no empty part, no NUL, and not
/// over the packer's length limit.
///
/// The container is not trusted: it is a download, and its entries are
/// written as root. Every name goes through here before it touches the disk.
pub fn relative_path(name: &str) -> Result<PathBuf> {
    ensure!(!name.is_empty(), "an entry has an empty name");
    ensure!(name.len() < MAX_NAME, "entry name too long: {name:?}");
    ensure!(!name.contains('\0'), "entry name has a NUL: {name:?}");
    ensure!(!name.contains('\\'), "entry name has a backslash: {name:?}");
    let mut path = PathBuf::new();
    for part in name.split('/') {
        ensure!(!part.is_empty(), "entry name has an empty part: {name:?}");
        ensure!(part != "." && part != "..", "entry name escapes: {name:?}");
        // A drive letter or a Windows separator would mean something else on
        // a Windows host; the archive never contains one.
        ensure!(
            Path::new(part).components().all(|c| matches!(c, Component::Normal(_))),
            "entry name has a foreign part: {name:?}"
        );
        path.push(part);
    }
    Ok(path)
}

/// Where an entry's link target points, as a path inside the jail.
///
/// Stored targets are root-relative (see the module documentation); a target
/// that already starts with `/` means the same thing. Anything that would
/// leave the root is refused.
pub fn link_target(stored: &str) -> Result<String> {
    let trimmed = stored.trim_end_matches('/');
    let bare = trimmed.strip_prefix('/').unwrap_or(trimmed);
    ensure!(!bare.is_empty(), "a link target is empty or the root: {stored:?}");
    // Checked for escapes; then the string itself is used rather than a
    // `PathBuf`, because a target is a path in the jail and this host's
    // separator is not the jail's.
    relative_path(bare).with_context(|| format!("link target {stored:?}"))?;
    let mut absolute = String::with_capacity(bare.len() + 1);
    absolute.push('/');
    absolute.push_str(bare);
    Ok(absolute)
}

struct Hashing<R> {
    inner: R,
    sha: Sha256,
    bytes: u64,
}

impl<R: Read> Read for Hashing<R> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let read = self.inner.read(buf)?;
        self.sha.update(&buf[..read]);
        self.bytes += read as u64;
        Ok(read)
    }
}

fn take_exact<R: Read>(reader: &mut R, buf: &mut [u8], at: &mut u64) -> Result<()> {
    reader.read_exact(buf).context("the payload ends in the middle of an entry")?;
    *at += buf.len() as u64;
    Ok(())
}

fn skip_exact<R: Read>(reader: &mut R, count: u64, at: &mut u64) -> Result<()> {
    let copied = io::copy(&mut reader.take(count), &mut io::sink())
        .context("the payload ends in the middle of an entry")?;
    ensure!(copied == count, "the payload ends in the middle of an entry");
    *at += count;
    Ok(())
}

fn walk<R: Read>(reader: &mut R, dest: Option<&Path>, durable: bool) -> Result<Summary> {
    let mut hashing = Hashing { inner: reader, sha: Sha256::new(), bytes: 0 };
    let mut at: u64 = 0;
    let mut summary = Summary::default();

    let mut header = [0u8; 12];
    take_exact(&mut hashing, &mut header, &mut at)?;
    ensure!(&header[..8] == MAGIC, "the payload does not start with AERAWEB1");
    let count = u32::from_le_bytes([header[8], header[9], header[10], header[11]]);
    ensure!(count > 0 && count <= MAX_ENTRIES, "the payload declares {count} entries");
    summary.entries = count;

    let mut links: HashSet<PathBuf> = HashSet::new();
    let mut name_bytes = Vec::with_capacity(MAX_NAME);

    for index in 0..count {
        let header_at = at;
        let mut entry = [0u8; 12];
        take_exact(&mut hashing, &mut entry, &mut at)?;
        let name_len = u16::from_le_bytes([entry[0], entry[1]]) as usize;
        let mode = u16::from_le_bytes([entry[2], entry[3]]);
        let data_len = u64::from_le_bytes(entry[4..12].try_into().unwrap());

        ensure!(
            name_len > 0 && name_len < MAX_NAME,
            "entry {index} has a name of {name_len} bytes"
        );
        ensure!(data_len <= MAX_FILE, "entry {index} is {data_len} bytes");
        ensure!(
            (mode == 0 || mode == 0o644 || mode == 0o755),
            "entry {index} has mode {mode:o}"
        );

        name_bytes.resize(name_len, 0);
        take_exact(&mut hashing, &mut name_bytes, &mut at)?;
        let name = std::str::from_utf8(&name_bytes)
            .with_context(|| format!("entry {index} has a name that is not UTF-8"))?;
        let path = relative_path(name).with_context(|| format!("entry {index}"))?;

        // The data starts at the next four-byte boundary of the container,
        // which is what the packer's BCJ filter needs. The next header then
        // follows the data with no padding of its own.
        let target_at = (header_at + 12 + name_len as u64).next_multiple_of(4);
        let pad = target_at - at;
        skip_exact(&mut hashing, pad, &mut at)?;
        ensure!(at.is_multiple_of(4), "entry {index} data is not aligned");
        ensure!(at + data_len <= MAX_EXPANDED, "the payload expands past {MAX_EXPANDED} bytes");

        // Nothing may be written through a link that was just made: the
        // order the packer emits is not a guarantee, and a link is the one
        // way a name can escape the directory it names.
        for ancestor in path.ancestors().skip(1) {
            ensure!(
                !links.contains(ancestor),
                "entry {name:?} would be written through the link {ancestor:?}"
            );
        }

        summary.data_bytes += data_len;

        match (mode, dest) {
            // A link: its data is the target, which is short.
            (0, Some(dest)) => {
                ensure!(data_len <= MAX_LINK_TARGET, "link {name:?} has a {data_len}-byte target");
                let mut stored = vec![0u8; data_len as usize];
                take_exact(&mut hashing, &mut stored, &mut at)?;
                let stored = std::str::from_utf8(&stored)
                    .with_context(|| format!("link {name:?} has a target that is not UTF-8"))?;
                let target = link_target(stored)?;
                let link = dest.join(&path);
                if let Some(parent) = link.parent() {
                    fs::create_dir_all(parent)
                        .with_context(|| format!("creating {}", parent.display()))?;
                }
                make_symlink(&target, &link)?;
                links.insert(path.clone());
                summary.symlinks += 1;
            }
            (0, None) => {
                skip_exact(&mut hashing, data_len, &mut at)?;
                summary.symlinks += 1;
            }
            (_, Some(dest)) => {
                let file_path = dest.join(&path);
                if let Some(parent) = file_path.parent() {
                    fs::create_dir_all(parent)
                        .with_context(|| format!("creating {}", parent.display()))?;
                }
                ensure!(!file_path.exists(), "entry {name:?} appears twice");
                let file = create_file(&file_path, mode)?;
                let mut writer = io::BufWriter::with_capacity(1 << 20, file);
                let copied = io::copy(&mut hashing.by_ref().take(data_len), &mut writer)
                    .with_context(|| format!("writing {name:?}"))?;
                ensure!(copied == data_len, "entry {name:?} is short");
                at += data_len;
                let file = writer.into_inner().map_err(|e| e.into_error())?;
                finish_file(&file, durable, &file_path)?;
                summary.files += 1;
            }
            (_, None) => {
                skip_exact(&mut hashing, data_len, &mut at)?;
                summary.files += 1;
            }
        }
    }

    // No index and no trailer: the last entry ends the payload.
    let mut tail = [0u8; 1];
    let extra = hashing.read(&mut tail).context("reading past the last entry")?;
    ensure!(extra == 0, "the payload has {} trailing bytes", extra);

    summary.expanded_bytes = hashing.bytes;
    summary.sha256 = hex::encode(hashing.sha.finalize());
    Ok(summary)
}

#[cfg(unix)]
fn create_file(path: &Path, mode: u16) -> Result<File> {
    use std::os::unix::fs::OpenOptionsExt;
    let file = OpenOptions::new()
        .write(true)
        .create_new(true)
        // The umask must not take the execute bit off a 0755 entry.
        .mode(mode as u32)
        .open(path)
        .with_context(|| format!("creating {}", path.display()))?;
    Ok(file)
}

#[cfg(not(unix))]
fn create_file(path: &Path, _mode: u16) -> Result<File> {
    let file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(path)
        .with_context(|| format!("creating {}", path.display()))?;
    Ok(file)
}

#[cfg(unix)]
fn finish_file(file: &File, durable: bool, path: &Path) -> Result<()> {
    if durable {
        file.sync_all().with_context(|| format!("flushing {}", path.display()))?;
    }
    Ok(())
}

#[cfg(not(unix))]
fn finish_file(_file: &File, _durable: bool, _path: &Path) -> Result<()> {
    Ok(())
}

#[cfg(unix)]
fn make_symlink(target: &str, link: &Path) -> Result<()> {
    std::os::unix::fs::symlink(target, link)
        .with_context(|| format!("linking {} to {target}", link.display()))
}

#[cfg(not(unix))]
fn make_symlink(_target: &str, link: &Path) -> Result<()> {
    bail!("this host cannot create the symbolic link {}", link.display())
}

#[cfg(unix)]
fn sync_dir(dir: &Path) -> Result<()> {
    if let Ok(handle) = File::open(dir) {
        handle.sync_all().with_context(|| format!("flushing {}", dir.display()))?;
    }
    Ok(())
}

#[cfg(not(unix))]
fn sync_dir(_dir: &Path) -> Result<()> {
    Ok(())
}

/// What an install must produce, from the plugin manifest.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Expectations {
    pub version: String,
    pub expanded_sha256: String,
    pub expanded_size: u64,
    pub entries: u32,
}

impl Expectations {
    /// Whether `summary` is exactly what these expectations describe.
    pub fn accept(&self, summary: &Summary) -> bool {
        summary.entries == self.entries
            && summary.expanded_bytes == self.expanded_size
            && summary.sha256.eq_ignore_ascii_case(&self.expanded_sha256)
    }

    pub fn mismatch(&self, summary: &Summary) -> Option<String> {
        if summary.entries != self.entries {
            return Some(format!("{} entries, expected {}", summary.entries, self.entries));
        }
        if summary.expanded_bytes != self.expanded_size {
            return Some(format!(
                "{} bytes expanded, expected {}",
                summary.expanded_bytes, self.expanded_size
            ));
        }
        if !summary.sha256.eq_ignore_ascii_case(&self.expanded_sha256) {
            return Some(format!("sha256 {}, expected {}", summary.sha256, self.expanded_sha256));
        }
        None
    }
}

/// What the install records beside `rootfs/` so the next boot can skip it.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Stamp {
    pub schema: u32,
    pub version: String,
    pub expanded_sha256: String,
    pub expanded_size: u64,
    pub entries: u32,
    /// Unix seconds, for the log and for telling an old install from a new.
    #[serde(default)]
    pub installed_at: u64,
}

impl Stamp {
    pub fn new(expect: &Expectations) -> Stamp {
        Stamp {
            schema: STAMP_SCHEMA,
            version: expect.version.clone(),
            expanded_sha256: expect.expanded_sha256.clone(),
            expanded_size: expect.expanded_size,
            entries: expect.entries,
            installed_at: SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .map(|d| d.as_secs())
                .unwrap_or(0),
        }
    }

    /// The stamp in `dir`, or `None` if it is missing, unreadable, or from
    /// another schema — all of which mean "not installed".
    pub fn read(dir: &Path) -> Option<Stamp> {
        let bytes = fs::read(dir.join(STAMP)).ok()?;
        let stamp: Stamp = serde_json::from_slice(&bytes).ok()?;
        (stamp.schema == STAMP_SCHEMA).then_some(stamp)
    }

    /// Write the stamp, flushed and renamed into place.
    pub fn write(&self, dir: &Path) -> Result<()> {
        let bytes = serde_json::to_vec_pretty(self)?;
        let tmp = dir.join(format!("{STAMP}.tmp"));
        let mut file = File::create(&tmp).with_context(|| format!("writing {}", tmp.display()))?;
        file.write_all(&bytes)?;
        file.write_all(b"\n")?;
        file.sync_all()?;
        fs::rename(&tmp, dir.join(STAMP))?;
        sync_dir(dir)
    }

    /// Whether this stamp describes an install `expect` would ask for.
    pub fn matches(&self, expect: &Expectations) -> bool {
        self.schema == STAMP_SCHEMA
            && self.version == expect.version
            && self.entries == expect.entries
            && self.expanded_size == expect.expanded_size
            && self.expanded_sha256.eq_ignore_ascii_case(&expect.expanded_sha256)
    }
}

/// Whether `dir` already holds the install `expect` describes.
///
/// Cheap enough to run at every start: the stamp, and a count of the tree
/// beside it (445 filesystem entries for 1.5.6).
pub fn installed(dir: &Path, expect: &Expectations) -> bool {
    let Some(stamp) = Stamp::read(dir) else { return false };
    if !stamp.matches(expect) {
        return false;
    }
    count_entries(&dir.join(ROOTFS)).is_some_and(|n| n == expect.entries)
}

fn count_entries(root: &Path) -> Option<u32> {
    // The files the jail binds into the runtime are the jail's, not the
    // package's: it makes them empty before binding, and they stay after it
    // goes. They are left out, or a runtime that has started once would
    // never look installed again.
    const JAILED: [&str; 2] = ["usr/share/fonts/skyward/MiSansVF.ttf", "usr/lib/libskyward_wpe_hook.so"];
    // Directories are made as the files need them and are not members, so the
    // count is of everything but them: 445 for the 1.5.6 runtime.
    let mut count = 0u32;
    let mut stack = vec![root.to_path_buf()];
    while let Some(dir) = stack.pop() {
        let listing = fs::read_dir(&dir).ok()?;
        for item in listing {
            let item = item.ok()?;
            if item.file_type().ok()?.is_dir() {
                stack.push(item.path());
            } else if !JAILED.iter().any(|jailed| item.path() == root.join(jailed)) {
                count += 1;
            }
        }
    }
    Some(count)
}

/// Unpack `container` into `dir`, replacing whatever was there.
///
/// The unpack goes to `rootfs.tmp` and is renamed into place only once it is
/// whole and matches `expect`, so a power cut leaves either the old install
/// or none, never half of one.
pub fn install(
    container: &Path,
    dir: &Path,
    expect: Option<&Expectations>,
    durable: bool,
) -> Result<Summary> {
    fs::create_dir_all(dir).with_context(|| format!("creating {}", dir.display()))?;
    let tmp = dir.join(ROOTFS_TMP);
    if tmp.exists() {
        // A previous install that did not finish.
        fs::remove_dir_all(&tmp).with_context(|| format!("clearing {}", tmp.display()))?;
    }
    fs::create_dir_all(&tmp)?;

    let attempt = (|| -> Result<Summary> {
        let mut reader = open(container)?;
        let summary = walk(&mut reader, Some(&tmp), durable)?;
        if let Some(expect) = expect
            && let Some(why) = expect.mismatch(&summary) {
                bail!("the unpacked runtime is not what the manifest says: {why}");
            }
        if durable {
            sync_dir(&tmp)?;
        }
        Ok(summary)
    })();

    let summary = match attempt {
        Ok(summary) => summary,
        Err(error) => {
            let _ = fs::remove_dir_all(&tmp);
            return Err(error);
        }
    };

    let rootfs = dir.join(ROOTFS);
    let old = dir.join("rootfs.old");
    if old.exists() {
        let _ = fs::remove_dir_all(&old);
    }
    if rootfs.exists() {
        fs::rename(&rootfs, &old).with_context(|| format!("moving {}", rootfs.display()))?;
    }
    fs::rename(&tmp, &rootfs).with_context(|| format!("moving {}", tmp.display()))?;
    sync_dir(dir)?;
    if old.exists() {
        let _ = fs::remove_dir_all(&old);
    }

    if let Some(expect) = expect {
        Stamp::new(expect).write(dir)?;
    }
    Ok(summary)
}

/// Where the runtime may live, most preferred first: the cache partition has
/// room, metadata usually does not, data is the fallback.
pub fn default_candidates() -> Vec<PathBuf> {
    ["/cache/skyward/autobrowser", "/metadata/skyward/autobrowser", "/data/skyward/autobrowser"]
        .iter()
        .map(PathBuf::from)
        .collect()
}

/// The first candidate with `needed` bytes free and a writable parent.
pub fn probe(candidates: &[PathBuf], needed: u64) -> Option<PathBuf> {
    candidates.iter().find(|dir| has_room(dir, needed)).cloned()
}

fn has_room(dir: &Path, needed: u64) -> bool {
    let Some(existing) = nearest_existing(dir) else { return false };
    if !writable(&existing) {
        return false;
    }
    available(&existing).is_none_or(|bytes| bytes >= needed)
}

fn nearest_existing(path: &Path) -> Option<PathBuf> {
    let mut probe = path.to_path_buf();
    loop {
        if probe.exists() {
            return Some(probe);
        }
        if !probe.pop() {
            return None;
        }
    }
}

fn writable(dir: &Path) -> bool {
    let probe = dir.join(format!(".skyward-browser-probe-{}", std::process::id()));
    match OpenOptions::new().write(true).create_new(true).open(&probe) {
        Ok(_) => {
            let _ = fs::remove_file(&probe);
            true
        }
        Err(_) => false,
    }
}

/// Free bytes on the filesystem `path` is on.
#[cfg(unix)]
pub fn available(path: &Path) -> Option<u64> {
    use std::ffi::CString;
    use std::os::unix::ffi::OsStrExt;
    let c = CString::new(path.as_os_str().as_bytes()).ok()?;
    let mut stats = std::mem::MaybeUninit::<libc::statvfs>::uninit();
    // SAFETY: `c` is a valid NUL-terminated path and `stats` is writable.
    let code = unsafe { libc::statvfs(c.as_ptr(), stats.as_mut_ptr()) };
    if code != 0 {
        return None;
    }
    // SAFETY: statvfs succeeded, so it initialised the structure.
    let stats = unsafe { stats.assume_init() };
    Some(stats.f_bavail * stats.f_frsize)
}

#[cfg(not(unix))]
pub fn available(_path: &Path) -> Option<u64> {
    None
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    /// A well-formed container of `entries`, built the way `pack.py` builds
    /// one: data aligned to four bytes counted from the start.
    fn build(entries: &[(&str, u16, &[u8])]) -> Vec<u8> {
        let mut out = Vec::new();
        out.extend_from_slice(MAGIC);
        out.extend_from_slice(&(entries.len() as u32).to_le_bytes());
        for (name, mode, data) in entries {
            let name = name.as_bytes();
            out.extend_from_slice(&(name.len() as u16).to_le_bytes());
            out.extend_from_slice(&mode.to_le_bytes());
            out.extend_from_slice(&(data.len() as u64).to_le_bytes());
            out.extend_from_slice(name);
            while out.len() % 4 != 0 {
                out.push(0);
            }
            out.extend_from_slice(data);
        }
        out
    }

    #[test]
    fn parses_a_container_with_awkward_lengths() {
        // Three lengths that each leave the next header unaligned, which is
        // exactly what the real payload does 445 times.
        let archive = build(&[
            ("etc/a", 0o644, b"one"),
            ("etc/bb", 0o644, b"two2"),
            ("usr/bin/ccc", 0o755, b"three"),
            ("usr/bin/d", 0o644, &[0xff; 7]),
        ]);
        let mut cursor = Cursor::new(archive.clone());
        let summary = walk(&mut cursor, None, false).expect("well formed");
        assert_eq!(summary.entries, 4);
        assert_eq!(summary.files, 4);
        assert_eq!(summary.symlinks, 0);
        assert_eq!(summary.data_bytes, 3 + 4 + 5 + 7);
        assert_eq!(summary.expanded_bytes, archive.len() as u64);
        assert_eq!(summary.sha256, hex::encode(Sha256::digest(&archive)));
    }

    #[test]
    fn expands_files_and_links() {
        let archive = build(&[
            ("usr/lib/library.so", 0o755, b"\x7fELF"),
            ("etc/hosts", 0o644, b"127.0.0.1 localhost\n"),
        ]);
        let dir = tempfile::tempdir().unwrap();
        let container = dir.path().join("runtime.bin");
        fs::write(&container, &archive).unwrap();
        let dest = dir.path().join("rootfs");
        let summary = expand(&container, &dest).unwrap();
        assert_eq!(summary.entries, 2);
        assert_eq!(fs::read(dest.join("etc/hosts")).unwrap(), b"127.0.0.1 localhost\n");
        assert_eq!(fs::read(dest.join("usr/lib/library.so")).unwrap(), b"\x7fELF");
    }

    #[cfg(unix)]
    #[test]
    fn writes_links_into_the_jail() {
        // The real payload stores root-relative targets; they must come out
        // absolute, because that is what the loader inside the jail reads.
        let archive = build(&[
            ("lib/ld-musl-aarch64.so.1", 0o755, b"\x7fELF"),
            ("usr/lib/libc.musl-aarch64.so.1", 0, b"lib/ld-musl-aarch64.so.1"),
        ]);
        let dir = tempfile::tempdir().unwrap();
        let container = dir.path().join("runtime.bin");
        fs::write(&container, &archive).unwrap();
        let dest = dir.path().join("rootfs");
        let summary = expand(&container, &dest).unwrap();
        assert_eq!(summary.symlinks, 1);
        let link = dest.join("usr/lib/libc.musl-aarch64.so.1");
        assert_eq!(fs::read_link(&link).unwrap().to_str().unwrap(), "/lib/ld-musl-aarch64.so.1");
        assert!(link.exists(), "the link resolves inside the jail");
    }

    #[test]
    fn refuses_escapes_and_odd_modes() {
        for name in ["../etc/passwd", "/etc/passwd", "etc/../../x", "etc//x", "etc/./x", "etc\\x"] {
            assert!(relative_path(name).is_err(), "{name:?} must be refused");
        }
        assert!(relative_path(&"a".repeat(MAX_NAME)).is_err());
        assert!(relative_path("usr/lib/ok").is_ok());

        assert_eq!(link_target("lib/ld-musl-aarch64.so.1").unwrap(), "/lib/ld-musl-aarch64.so.1");
        assert_eq!(link_target("/lib/ld-musl-aarch64.so.1").unwrap(), "/lib/ld-musl-aarch64.so.1");
        assert!(link_target("../outside").is_err());
        assert!(link_target("").is_err());
        assert!(link_target("/").is_err());

        // A mode the packer never writes.
        let mut archive = build(&[("etc/a", 0o644, b"x")]);
        let mode_at = 12 + 2;
        archive[mode_at..mode_at + 2].copy_from_slice(&0o600u16.to_le_bytes());
        let mut cursor = Cursor::new(archive);
        let error = walk(&mut cursor, None, false).unwrap_err().to_string();
        assert!(error.contains("mode"), "{error}");
    }

    #[test]
    fn refuses_truncated_and_trailing_bytes() {
        let archive = build(&[("etc/a", 0o644, b"0123456789")]);
        let mut cursor = Cursor::new(archive[..archive.len() - 3].to_vec());
        assert!(walk(&mut cursor, None, false).is_err());

        let mut longer = archive.clone();
        longer.push(0);
        let mut cursor = Cursor::new(longer);
        assert!(walk(&mut cursor, None, false).is_err());

        let mut bad = archive;
        bad[..8].copy_from_slice(b"AERAWEB2");
        let mut cursor = Cursor::new(bad);
        assert!(walk(&mut cursor, None, false).is_err());
    }

    /// The payload this was written against, if the tree that produced the
    /// design note is still on the machine. The numbers are the manifest's.
    fn real_runtime() -> Option<PathBuf> {
        if let Some(path) = std::env::var_os("SKYWARD_BROWSER_RUNTIME") {
            let path = PathBuf::from(path);
            return path.is_file().then_some(path);
        }
        let candidates = [
            PathBuf::from(r"D:\dsh-workspace\tmp\aerabrowser\dl\runtime.bin"),
            PathBuf::from("/d/dsh-workspace/tmp/aerabrowser/dl/runtime.bin"),
        ];
        candidates.into_iter().find(|path| path.is_file())
    }

    #[test]
    fn the_real_payload_is_exactly_what_was_measured() {
        let Some(path) = real_runtime() else {
            eprintln!("real runtime.bin not present; keeping the measured-numbers test for CI");
            return;
        };
        let summary = verify(&path).expect("the measured payload parses");
        assert_eq!(summary.entries, 445);
        assert_eq!(summary.files, 443);
        assert_eq!(summary.symlinks, 2);
        assert_eq!(summary.data_bytes, 210_789_110);
        assert_eq!(summary.expanded_bytes, 210_809_085, "consumed == total, no trailing bytes");
        assert_eq!(
            summary.sha256,
            "dca7711d64a7ed34634afffa00395fd7b2436b5492f81879fe72c0cabbbae974"
        );

        // And the same container zstd-wrapped reads the same.
        let dir = tempfile::tempdir().unwrap();
        let packed = dir.path().join("runtime.zst");
        let mut source = File::open(&path).unwrap();
        let mut encoder =
            zstd::stream::write::Encoder::new(File::create(&packed).unwrap(), 3).unwrap();
        io::copy(&mut source, &mut encoder).unwrap();
        encoder.finish().unwrap();
        assert_eq!(sniff(&packed).unwrap(), Container::Zstd);
        let zstd_summary = verify(&packed).unwrap();
        assert_eq!(zstd_summary, summary);
    }

    /// The file `tools/aera-repack` makes, when it is at hand.
    ///
    /// Point `SKYWARD_BROWSER_RUNTIME_ZST` at `runtime.zst`, or leave it next
    /// to the payload as `runtime.zst`, to run this against the real release
    /// rather than the one this test packed itself.
    #[test]
    fn the_repacked_zstd_reads_the_same_as_the_payload() {
        let Some(path) = real_runtime() else { return };
        let packed = std::env::var_os("SKYWARD_BROWSER_RUNTIME_ZST")
            .map(PathBuf::from)
            .unwrap_or_else(|| path.with_extension("zst"));
        if !packed.is_file() {
            eprintln!("no {}; run tools/aera-repack first", packed.display());
            return;
        }
        let plain = verify(&path).expect("the payload parses");
        let repacked = verify(&packed).expect("the repacked zstd parses");
        assert_eq!(repacked, plain, "{} is not the same container", packed.display());
    }

    #[test]
    fn a_stamp_round_trips_and_rules_the_install() {
        let expect = Expectations {
            version: "1.5.6".into(),
            expanded_sha256: "ab".repeat(32),
            expanded_size: 210_809_085,
            entries: 445,
        };
        let dir = tempfile::tempdir().unwrap();
        assert!(!installed(dir.path(), &expect));
        Stamp::new(&expect).write(dir.path()).unwrap();
        let stamp = Stamp::read(dir.path()).unwrap();
        assert!(stamp.matches(&expect));
        // The stamp says so, but there is no rootfs yet.
        assert!(!installed(dir.path(), &expect));
        fs::create_dir_all(dir.path().join(ROOTFS).join("etc")).unwrap();
        fs::write(dir.path().join(ROOTFS).join("etc/a"), b"x").unwrap();
        assert_eq!(count_entries(&dir.path().join(ROOTFS)), Some(1));
        let mut other = expect.clone();
        other.version = "1.5.7".into();
        assert!(!stamp.matches(&other));
    }
}
