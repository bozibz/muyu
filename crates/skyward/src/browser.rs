//! The browser engine, and the runtime package it runs from.
//!
//! The engine is a WPE WebKit built for the recovery's own libraries, and it
//! is not in the ramdisk: it is a runtime package of about 52 MB that is
//! fetched the first time the browser page is opened, checked against the
//! digest this build was made with, and expanded to about 201 MB under
//! [`base`]. This module owns the package on the phone and the engine running
//! from it; the pages themselves are `skyward_ui` and the loop is
//! `crate::ui`.

use anyhow::{bail, ensure, Context, Result};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::AtomicBool;
use std::sync::Arc;
use std::time::Duration;
use skyward_browser::runtime::{self, Expectations};
use skyward_browser::{Browser, Config};
use skyward_net::download::{self, Progress};
use skyward_net::http::Servers;

pub use skyward_browser::{DownloadStage, Event, Out, Touch};

/// Where the runtime package is fetched from when the phone has no copy.
///
/// The asset is published beside the recovery build, under a tag of its own
/// (`runtime-v1.5.8`), so that publishing a recovery does not move it.
pub const RUNTIME_URL: &str =
    "https://github.com/Remoparrot/skyward-vermeer/releases/download/runtime-v1.5.8/runtime.zst";

/// Mirrors in front of [`RUNTIME_URL`], tried in order when the phone cannot
/// reach GitHub itself.
///
/// They take the release's URL after their own host and hand back the same
/// bytes, so the digest this build checks is unaffected. A phone behind a
/// network that resets plain `github.com` connections — which is what the
/// first fetch tried — gets through on one of these.
const RUNTIME_MIRRORS: [&str; 4] = [
    "https://ghfast.top/",
    "https://gh-proxy.com/",
    "https://ghproxy.net/",
    "https://gh-proxy.org/",
];

/// Every URL the package is fetched from, the release itself first.
fn runtime_urls() -> Vec<String> {
    let mut urls = vec![RUNTIME_URL.to_string()];
    urls.extend(RUNTIME_MIRRORS.iter().map(|base| format!("{base}{RUNTIME_URL}")));
    urls
}

/// The package this build was made against: 61,915,813 bytes, sha256
/// `36bb30c218de082fe3c49dfdd34e8ce48524790a0a1d1a7a076668f38ac82a3a`.
/// What it expands to is what [`expectations`] checks, member by member.
pub const RUNTIME_BYTES: u64 = 61_915_813;

/// The runtime version the expectations were taken from.
const RUNTIME_VERSION: &str = "1.5.8";
/// sha256 of the 240,725,909 bytes the package expands to.
const EXPANDED_SHA256: &str = "70c26a234b0e74d2da397e64718022e675987345caceeb80ca4393da571215be";
/// The expanded size those bytes make: `expanded_bytes` in the manifest.
const EXPANDED_BYTES: u64 = 240_725_909;
/// How many members the package holds: directories are not members.
const ENTRIES: u32 = 464;

/// The package's name inside [`base`].
const PACKAGE: &str = "runtime.zst";
/// Where the browser writes what it did and what went wrong, as the build
/// this port follows does: on the phone's own storage, so it can be read
/// after the recovery has gone.
const LOG: &str = "/sdcard/Skyward/browser.log";

/// Add a line to [`LOG`], and to the kernel log, best effort: a phone whose
/// storage is not mounted still gets the kernel's copy.
pub fn note(line: &str) {
    let _ = skyward_sys::kmsg(&format!("browser: {line}"));
    let path = Path::new(LOG);
    if let Some(dir) = path.parent() {
        let _ = fs::create_dir_all(dir);
    }
    use std::io::Write;
    if let Ok(mut file) = fs::OpenOptions::new().create(true).append(true).open(path) {
        let _ = writeln!(file, "{line}");
    }
}
/// Where the runtime and the engine's own files live once the data
/// partition is open.
const DATA: &str = "/data/skyward/browser";
/// Where they live before it is: the cache partition has room, and the
/// package is fetched again another start.
const CACHE: &str = "/cache/skyward/browser";

/// How long one poll waits for the engine to have something to say. Short
/// enough that the page a finger works is never held up by it.
pub const POLL: Duration = Duration::ZERO;

/// The runtime the engine must be started from, as this build expects it.
pub fn expectations() -> Expectations {
    Expectations {
        version: RUNTIME_VERSION.into(),
        expanded_sha256: EXPANDED_SHA256.into(),
        expanded_size: EXPANDED_BYTES,
        entries: ENTRIES,
    }
}

/// Where the runtime is kept: the data partition when it is open, since a
/// package there survives restarts, and the cache partition until it is.
pub fn base(data_open: bool) -> PathBuf {
    PathBuf::from(if data_open { DATA } else { CACHE })
}

/// How far fetching and unpacking the runtime has come, told to the page as
/// it goes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Step {
    /// The package is being downloaded: `done` of `total` bytes, when the
    /// server says how many.
    Fetching { done: u64, total: Option<u64> },
    /// The package is whole, and is being checked and expanded.
    Unpacking,
    /// The runtime is in place and the engine can be started.
    Ready,
}

/// Make sure the runtime is in `base`: download the package when it is not
/// there or not whole, check and expand it. `stop` ends the download early.
///
/// A runtime already installed is taken as it is; the check of the stamp is
/// the check of every byte, and the expanded members are counted again, so a
/// package half expanded by an earlier start is expanded again rather than
/// trusted.
pub fn prepare(base: &Path, servers: Servers, stop: &AtomicBool, told: &mut dyn FnMut(Step)) -> Result<()> {
    let expect = expectations();
    if runtime::installed(base, &expect) {
        note(&format!("runtime already under {}", base.display()));
        told(Step::Ready);
        return Ok(());
    }
    fs::create_dir_all(base).with_context(|| format!("creating {}", base.display()))?;
    let package = base.join(PACKAGE);
    if !whole(&package) {
        // A package shorter than the one expected is a download cut short,
        // not one to unpack: start it again.
        if package.exists() {
            fs::remove_file(&package).with_context(|| format!("removing {}", package.display()))?;
        }
        fetch(&package, servers, stop, told)?;
    }
    note(&format!("unpacking {} into {}", package.display(), base.display()));
    told(Step::Unpacking);
    let durable = base.starts_with(DATA);
    runtime::install(&package, base, Some(&expect), durable).with_context(|| {
        format!(
            "expanding the browser runtime {} (sha256 {EXPANDED_SHA256})",
            package.display()
        )
    })?;
    note(&format!("runtime ready under {}", base.display()));
    told(Step::Ready);
    Ok(())
}

/// Whether `package` is all of the runtime's bytes, as far as its length
/// says: the digest itself is checked while it is expanded.
fn whole(package: &Path) -> bool {
    fs::metadata(package).is_ok_and(|meta| meta.len() == RUNTIME_BYTES)
}

/// Download the runtime package to `package`, telling how far it is.
///
/// The release is tried first and each mirror in turn after it: the first
/// place that hands back all of the package's bytes wins, and the digest is
/// still checked when the package is expanded.
fn fetch(package: &Path, servers: Servers, stop: &AtomicBool, told: &mut dyn FnMut(Step)) -> Result<()> {
    let mut last: Option<anyhow::Error> = None;
    for url in runtime_urls() {
        if stop.load(std::sync::atomic::Ordering::Relaxed) {
            bail!("the browser was closed before its runtime arrived");
        }
        told(Step::Fetching { done: 0, total: Some(RUNTIME_BYTES) });
        match fetch_from(&url, package, servers.clone(), stop, told) {
            Ok(()) => return Ok(()),
            Err(failure) => {
                last = Some(failure);
                let _ = fs::remove_file(package);
            }
        }
    }
    Err(last.unwrap_or_else(|| anyhow::anyhow!("no place to fetch the browser runtime from")))
}

/// Fetch the package from one URL, telling how far it is.
fn fetch_from(
    url: &str,
    package: &Path,
    servers: Servers,
    stop: &AtomicBool,
    told: &mut dyn FnMut(Step),
) -> Result<()> {
    let started = std::time::Instant::now();
    match ranged(url, package, servers.clone(), stop, told) {
        Ok(()) => {}
        Err(e) if e.downcast_ref::<NoRanges>().is_some() => {
            // The place sends the whole package whatever range is asked for:
            // one stream it is, the parts given up.
            let _ = fs::remove_file(package);
            for k in 0..RUNTIME_STREAMS {
                let _ = fs::remove_file(part(package, k));
            }
            single(url, package, servers, stop, told)?;
        }
        Err(e) => return Err(e),
    }
    // How fast it came, so one mirror can be told from another.
    let took = started.elapsed().as_secs_f32().max(0.1);
    note(&format!("the runtime came from {url} at {:.0} KB/s", RUNTIME_BYTES as f32 / 1024.0 / took));
    if !whole(package) {
        let len = fs::metadata(package).map_or(0, |meta| meta.len());
        bail!(
            "the browser runtime downloaded from {url} is {len} bytes, not the {RUNTIME_BYTES} this build expects"
        );
    }
    Ok(())
}

/// How many connections the runtime is fetched over at once: one stream over
/// a WLAN's round trip fills only part of the link, and each more one adds its
/// own share.
const RUNTIME_STREAMS: u64 = 4;

/// A place that answered a range request with the whole package, so the
/// package cannot be fetched in parts from it.
#[derive(Debug)]
struct NoRanges;

impl std::fmt::Display for NoRanges {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        out.write_str("the place does not send ranges")
    }
}

impl std::error::Error for NoRanges {}

/// A part's file, beside the package.
fn part(package: &Path, k: u64) -> PathBuf {
    package.with_extension(format!("part{k}"))
}

/// Fetch the package over [`RUNTIME_STREAMS`] connections at once, each a
/// range of it into a part file of its own, then put the parts together.
/// A part already there is taken as it is, so a fetch cut off goes on from
/// where it stopped.
fn ranged(url: &str, package: &Path, servers: Servers, stop: &AtomicBool, told: &mut dyn FnMut(Step)) -> Result<()> {
    let len = RUNTIME_BYTES;
    let streams = RUNTIME_STREAMS.min(len.max(1));
    let chunk = len.div_ceil(streams);
    let done = Arc::new(std::sync::atomic::AtomicU64::new(0));
    let give_up = Arc::new(AtomicBool::new(false));
    let mut workers = Vec::new();
    let mut failure: Option<Result<(), NoRanges>> = None;
    for k in 0..streams {
        let start = k * chunk;
        let end = ((k + 1) * chunk).min(len).saturating_sub(1);
        if start > end {
            continue;
        }
        let path = part(package, k);
        let have = fs::metadata(&path).map(|meta| meta.len()).unwrap_or(0);
        let want = end - start + 1;
        if have >= want {
            done.fetch_add(want, std::sync::atomic::Ordering::Relaxed);
            continue;
        }
        let agent = skyward_net::http::agent(servers.clone());
        let (url, done, give_up) = (url.to_string(), done.clone(), give_up.clone());
        let handle = std::thread::Builder::new().name(format!("runtime-part{k}")).spawn(move || {
            stream(&agent, &url, &path, start + have, end, &done, &give_up)
        })?;
        workers.push(handle);
    }
    while workers.iter().any(|worker| !worker.is_finished()) {
        told(Step::Fetching { done: done.load(std::sync::atomic::Ordering::Relaxed), total: Some(len) });
        if stop.load(std::sync::atomic::Ordering::Relaxed) {
            give_up.store(true, std::sync::atomic::Ordering::Relaxed);
            bail!("the browser was closed before its runtime arrived");
        }
        std::thread::sleep(std::time::Duration::from_millis(200));
    }
    for worker in workers {
        match worker.join() {
            Ok(Ok(())) => {}
            Ok(Err(e)) => {
                if e.downcast_ref::<NoRanges>().is_some() {
                    failure = Some(Err(NoRanges));
                } else {
                    return Err(e);
                }
            }
            Err(_) => anyhow::bail!("a part of the runtime download stopped in a panic"),
        }
    }
    if let Some(no_ranges) = failure {
        return no_ranges.map_err(anyhow::Error::from);
    }
    // The parts, in order, are the package.
    let mut out = fs::File::create(package).with_context(|| format!("create {}", package.display()))?;
    for k in 0..streams {
        let path = part(package, k);
        if !path.exists() {
            continue;
        }
        let mut from = fs::File::open(&path).with_context(|| format!("open {}", path.display()))?;
        std::io::copy(&mut from, &mut out).with_context(|| format!("put {} together", path.display()))?;
        fs::remove_file(&path).with_context(|| format!("remove {}", path.display()))?;
    }
    out.sync_all().with_context(|| format!("flush {}", package.display()))?;
    told(Step::Fetching { done: done.load(std::sync::atomic::Ordering::Relaxed), total: Some(len) });
    Ok(())
}

/// One range of the package, from `first` to `last` inclusive, into `path`
/// from its end on.
fn stream(
    agent: &ureq::Agent,
    url: &str,
    path: &Path,
    first: u64,
    last: u64,
    done: &std::sync::atomic::AtomicU64,
    give_up: &AtomicBool,
) -> Result<()> {
    use std::io::Read;
    let mut response = agent
        .get(url)
        .header("Range", &format!("bytes={first}-{last}"))
        .call()
        .with_context(|| format!("ask {url} for bytes {first}-{last}"))?;
    if response.status().as_u16() != 206 {
        return Err(anyhow::Error::from(NoRanges));
    }
    let mut file = fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(path)
        .with_context(|| format!("open {}", path.display()))?;
    let mut body = response.body_mut().with_config().limit(last - first + 1).reader();
    let mut buf = vec![0u8; 256 * 1024];
    loop {
        if give_up.load(std::sync::atomic::Ordering::Relaxed) {
            return Ok(());
        }
        let n = body.read(&mut buf).context("read a part of the runtime")?;
        if n == 0 {
            break;
        }
        std::io::Write::write_all(&mut file, &buf[..n]).context("write a part of the runtime")?;
        done.fetch_add(n as u64, std::sync::atomic::Ordering::Relaxed);
    }
    Ok(())
}

/// Fetch the package from one URL as one stream, the way every download goes.
fn single(url: &str, package: &Path, servers: Servers, stop: &AtomicBool, told: &mut dyn FnMut(Step)) -> Result<()> {
    let agent = skyward_net::http::agent(servers);
    // The runtime download is not a page's download: it cannot be paused,
    // only given up on, and the page leaving the browser stops it.
    let mut progress = |step: Progress| match step {
        Progress::Checking { done, total } | Progress::Downloading { done, total } => {
            told(Step::Fetching { done, total: Some(total) });
        }
    };
    download::fetch(
        &agent,
        url,
        package,
        &download::Sum::Sha256("36bb30c218de082fe3c49dfdd34e8ce48524790a0a1d1a7a076668f38ac82a3a".into()),
        Some(RUNTIME_BYTES),
        stop,
        &mut progress,
    )
    .with_context(|| format!("downloading the browser runtime from {url}"))
}

/// The engine, running from the runtime in a base folder.
pub struct Host {
    browser: Browser,
}

impl Host {
    /// Start the engine from the runtime under `base`, in its jail, with its
    /// own profile beside it.
    ///
    /// Where the engine's downloads land follows the data partition: the
    /// phone's own `Download` folder while it is open, and the runtime's own
    /// folder until it is, since the jail cannot bind a folder that is not
    /// there.
    pub fn open(base: &Path, data_open: bool) -> Result<Host> {
        ensure_gpu();
        let mut config = Config::new(base.join(runtime::ROOTFS));
        let downloads = if data_open {
            PathBuf::from("/sdcard/Download/Skyward")
        } else {
            base.join("downloads")
        };
        fs::create_dir_all(&downloads).with_context(|| format!("creating {}", downloads.display()))?;
        let downloads_shown = downloads.display().to_string();
        config.downloads = downloads;
        // The pages speak every language the recovery does; the font the
        // ramdisk already carries makes the ones it does not embed readable.
        let font = Path::new("/skyward/MiSansVF.ttf");
        if font.is_file() {
            config = config.with_font(font);
        }
        // The hook the runtime does not carry: the mobile user agent and the
        // navigation-to-download policy of the browser this port follows.
        let hook = Path::new("/skyward/libskyward_wpe_hook.so");
        if hook.is_file() {
            config = config.with_hook(hook);
        }
        note(&format!("starting the engine from {} (downloads {downloads_shown})", base.display()));
        let browser = Browser::open(&config).map_err(|e| {
            note(&format!("the engine did not start: {e}"));
            anyhow::anyhow!("{e}")
        })?;
        note(&format!("engine started, {} bytes a frame", browser.frame_size().0 * browser.frame_size().1 * 4));
        Ok(Host { browser })
    }

    /// What the engine has to say, waiting at most [`POLL`] for it. Each
    /// frame told of here is acknowledged, and stays valid until the next
    /// poll.
    pub fn poll(&mut self) -> Result<Vec<Event>> {
        self.browser.poll(POLL).map_err(|e| anyhow::anyhow!("{e}"))
    }

    /// The socket the engine answers on, readable when it has news: the
    /// loop waits on it along with everything else, so a frame wakes it
    /// rather than a timer.
    pub fn fd(&self) -> i32 {
        self.browser.fd()
    }

    /// Tell the engine what the page asks of it.
    pub fn send(&mut self, out: Out) -> Result<()> {
        self.browser.send(out).map_err(|e| anyhow::anyhow!("{e}"))
    }

    /// The frame with this sequence, as `B, G, R, A` pixels.
    pub fn frame(&self, sequence: u32) -> &[u8] {
        self.browser.frame(sequence)
    }

    /// How big a frame is.
    pub fn frame_size(&self) -> (u32, u32) {
        self.browser.frame_size()
    }

    /// Stop the engine, waiting for it to go.
    pub fn close(self) -> Result<()> {
        self.browser.close().map_err(|e| anyhow::anyhow!("{e}"))
    }
}

/// Make the GPU usable before the engine starts.
///
/// The recovery kernel does not bring the GPU up on its own: the driver is a
/// `vendor_dlkm` module, and its firmware lives in the vendor image's
/// `firmware` directory, which the vfat `firmware_mnt` mount hides from the
/// kernel's search path. Turnip opens `/dev/kgsl-3d0`, so copy the GPU's
/// firmware out of the vendor image into `/lib/firmware` and load the module
/// before the jail is built.
fn ensure_gpu() {
    use std::os::unix::fs::PermissionsExt;

    let node = Path::new("/dev/kgsl-3d0");
    if opens(node) {
        let _ = fs::set_permissions(node, fs::Permissions::from_mode(0o666));
        return;
    }
    if let Err(e) = prepare_gpu() {
        let _ = skyward_sys::kmsg(&format!("browser: the GPU is not ready: {e:#}"));
        return;
    }
    // devtmpfs makes the node while the driver probes; give it a moment.
    for _ in 0..20 {
        if opens(node) {
            let _ = fs::set_permissions(node, fs::Permissions::from_mode(0o666));
            return;
        }
        std::thread::sleep(Duration::from_millis(100));
    }
    let _ = skyward_sys::kmsg("browser: /dev/kgsl-3d0 still does not open; the page will say so");
}

/// Copy the GPU's firmware out of the vendor image and load `msm_kgsl`.
fn prepare_gpu() -> Result<()> {
    let firmware = Path::new("/lib/firmware");
    fs::create_dir_all(firmware).with_context(|| format!("make {}", firmware.display()))?;

    // The vendor image is mounted at /vendor, but its `firmware` directory is
    // covered by the firmware_mnt vfat mount; mount the image once more at a
    // private point and copy what the GPU driver asks for.
    if let Some(source) = block_source_of("/vendor") {
        let mount_point = Path::new("/skyward/run/vendor");
        fs::create_dir_all(mount_point).with_context(|| format!("make {}", mount_point.display()))?;
        let _ = Command::new("/system/bin/umount").arg(mount_point).status();
        let mounted = Command::new("/system/bin/mount")
            .arg("-o")
            .arg("ro")
            .arg(&source)
            .arg(mount_point)
            .status()
            .map(|status| status.success())
            .unwrap_or(false);
        if mounted {
            if let Err(e) = copy_gpu_firmware(&mount_point.join("firmware"), firmware) {
                let _ = skyward_sys::kmsg(&format!("browser: copying the GPU firmware: {e:#}"));
            }
            let _ = Command::new("/system/bin/umount").arg(mount_point).status();
        } else {
            let _ = skyward_sys::kmsg(&format!(
                "browser: could not mount {source} at {}",
                mount_point.display()
            ));
        }
    }
    // Some devices expose the files directly; take them when they are there.
    if !has_gpu_firmware(firmware) {
        let _ = copy_gpu_firmware(Path::new("/vendor/firmware"), firmware);
    }
    // The kernel's compiled-in search path does not always include
    // /lib/firmware; the loader's own path parameter does.
    let _ = fs::write(
        "/sys/module/firmware_class/parameters/path",
        firmware.to_string_lossy().as_bytes(),
    );

    if !module_loaded("msm_kgsl") {
        let module = ["/vendor_dlkm/lib/modules/msm_kgsl.ko", "/vendor/lib/modules/msm_kgsl.ko"]
            .into_iter()
            .map(Path::new)
            .find(|path| path.is_file())
            .context("no msm_kgsl.ko under /vendor_dlkm/lib/modules or /vendor/lib/modules")?;
        let status = Command::new("/system/bin/insmod")
            .arg(module)
            .status()
            .with_context(|| format!("run insmod {}", module.display()))?;
        ensure!(status.success(), "insmod {} failed ({status})", module.display());
    }
    Ok(())
}

/// Whether a device node can be opened for reading and writing.
fn opens(path: &Path) -> bool {
    fs::OpenOptions::new().read(true).write(true).open(path).is_ok()
}

/// Whether `/proc/modules` lists a module.
fn module_loaded(name: &str) -> bool {
    fs::read_to_string("/proc/modules")
        .map(|modules| modules.lines().any(|line| line.split(' ').next() == Some(name)))
        .unwrap_or(false)
}

/// The block device behind a mount point, from `/proc/mounts`.
fn block_source_of(target: &str) -> Option<String> {
    let mounts = fs::read_to_string("/proc/mounts").ok()?;
    for line in mounts.lines() {
        let mut fields = line.split_whitespace();
        let source = fields.next()?;
        let point = fields.next()?;
        if point == target && source.starts_with("/dev/block/") {
            return Some(source.to_string());
        }
    }
    None
}

/// Whether the directory holds at least one file the GPU driver asks for.
fn has_gpu_firmware(dir: &Path) -> bool {
    fs::read_dir(dir)
        .map(|entries| entries.flatten().any(|entry| is_gpu_firmware(&entry.file_name().to_string_lossy())))
        .unwrap_or(false)
}

/// Copy the files the GPU driver asks for; returns how many were new.
fn copy_gpu_firmware(from: &Path, to: &Path) -> Result<usize> {
    use std::os::unix::fs::PermissionsExt;

    let mut copied = 0;
    let entries = fs::read_dir(from).with_context(|| format!("read {}", from.display()))?;
    for entry in entries {
        let entry = entry?;
        let name = entry.file_name();
        if !is_gpu_firmware(&name.to_string_lossy()) {
            continue;
        }
        let dest = to.join(&name);
        if dest.is_file() {
            continue;
        }
        fs::copy(entry.path(), &dest)
            .with_context(|| format!("copy {} to {}", entry.path().display(), dest.display()))?;
        let _ = fs::set_permissions(&dest, fs::Permissions::from_mode(0o644));
        copied += 1;
    }
    Ok(copied)
}

/// The names the Adreno driver asks the firmware loader for.
///
/// The shader engine's `_sqe.fw` and management unit's `_gmu.bin` were the
/// whole list on the GPUs of the first devices; the newer ones (gen80000 and
/// on) also ask for an `_aqe.fw`, and every generation's `_zap.` image is
/// worth having: without it the driver takes the path up, but a later stage
/// fails or the node stops opening.
fn is_gpu_firmware(name: &str) -> bool {
    name.ends_with("_sqe.fw")
        || name.ends_with("_aqe.fw")
        || name.starts_with("gmu_gen")
        || name.ends_with("_gmu.bin")
        || name.contains("_zap.")
}
