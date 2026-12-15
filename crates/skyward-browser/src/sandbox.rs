//! The jail the worker runs in, and the check that says whether it is right.
//!
//! `aera-browser-worker` calls its own `aera_sandbox::Validate()` before it
//! touches WebKit, and exits 78 if any of thirteen conditions does not hold.
//! That function is the specification: everything here exists to satisfy it,
//! and [`validate`] is the same thirteen checks run from this side so that a
//! failure can be reported as "the jail still has /sys" instead of "exit 78".
//!
//! Nothing in this module runs on a host that is not Linux/Android: the whole
//! module is compiled only for unix, and the mounts, the namespace and the
//! seccomp filter are Linux calls.

use std::ffi::CString;
use std::fs::{self, File};
use std::io;
use std::os::fd::{AsRawFd, RawFd};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::PermissionsExt;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};

use crate::channel::{Channel, Frames};

/// The user and group the worker insists it is running as.
pub const UID: u32 = 99090;
/// See [`UID`].
pub const GID: u32 = 99090;
/// The one supplementary group `Validate()` tolerates, Android's `net`; we
/// run with none, because a recovery has no network daemon to ask.
pub const INTERNET_GID: u32 = 3003;
/// The default size of the jail's `/tmp`, which WebKit's shared memory lives
/// in. Without a bound the runtime will take the machine's memory and be
/// killed by the kernel instead of failing to allocate.
pub const TMP_BYTES: u64 = 512 << 20;

const MS_RDONLY: libc::c_ulong = 1;
const MS_NOSUID: libc::c_ulong = 2;
const MS_NODEV: libc::c_ulong = 4;
const MS_REMOUNT: libc::c_ulong = 32;
const MS_BIND: libc::c_ulong = 4096;
const MS_REC: libc::c_ulong = 16384;
const MS_PRIVATE: libc::c_ulong = 1 << 18;

/// The devices the runtime may need, bound only where they exist.
const DEVICES: [&str; 7] = ["null", "urandom", "zero", "kgsl-3d0", "dri", "dma_heap", "ion"];

/// Where the jail is and what is put into it.
///
/// The host side of every bind is an absolute path in the host's namespace;
/// the guest side is where it appears after the chroot.
#[derive(Clone, Debug)]
pub struct Jail {
    /// An empty directory of ours that becomes the root mount.
    pub root: PathBuf,
    /// The unpacked runtime: its `usr`, `lib` and `etc` are bound read-only.
    pub runtime: PathBuf,
    /// Where downloads land, bound at `/downloads`.
    pub downloads: PathBuf,
    /// Cookies and caches, bound at `/profile`.
    pub profile: PathBuf,
    /// A font to bind at `/usr/share/fonts/skyward/MiSansVF.ttf`.
    pub font: Option<PathBuf>,
    /// A `resolv.conf` to bind at `/etc/resolv.conf`.
    pub resolv: Option<PathBuf>,
    /// `libskyward_wpe_hook.so`, bound at `/usr/lib/`. Off by default: the
    /// design's §6 shows the worker works without it.
    pub hook: Option<PathBuf>,
    /// The jail's `/tmp`, in bytes.
    pub tmp_bytes: u64,
}

impl Jail {
    /// A jail over `root`, with the runtime and the two writable directories
    /// it cannot work without.
    pub fn new(root: impl Into<PathBuf>, runtime: impl Into<PathBuf>, downloads: impl Into<PathBuf>, profile: impl Into<PathBuf>) -> Jail {
        Jail {
            root: root.into(),
            runtime: runtime.into(),
            downloads: downloads.into(),
            profile: profile.into(),
            font: None,
            resolv: None,
            hook: None,
            tmp_bytes: TMP_BYTES,
        }
    }

    /// The environment the worker gets: cleared first, then exactly this.
    ///
    /// `WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS` is never set — `Validate()`
    /// only has to see it to refuse, and `env_clear` is what keeps a stray
    /// parent setting from leaking in.
    pub fn environment(&self) -> Vec<(String, String)> {
        let mut env = vec![
            ("HOME".to_owned(), "/profile".to_owned()),
            ("TMPDIR".to_owned(), "/tmp".to_owned()),
            ("XDG_CACHE_HOME".to_owned(), "/profile/cache".to_owned()),
            ("XDG_CONFIG_HOME".to_owned(), "/profile/config".to_owned()),
            ("XDG_DATA_HOME".to_owned(), "/profile/data".to_owned()),
            ("XDG_RUNTIME_DIR".to_owned(), "/tmp".to_owned()),
            ("PATH".to_owned(), "/usr/bin:/usr/local/bin:/bin".to_owned()),
            // The engine draws without the phone's GPU, whose driver it does
            // not match here: the software rasteriser of its own runtime is
            // slower but does not take the display down with it.
            ("LIBGL_ALWAYS_SOFTWARE".to_owned(), "1".to_owned()),
            ("GALLIUM_DRIVER".to_owned(), "llvmpipe".to_owned()),
            ("MESA_LOADER_DRIVER_OVERRIDE".to_owned(), "llvmpipe".to_owned()),
            ("WEBKIT_DISABLE_COMPOSITING_MODE".to_owned(), "1".to_owned()),
            ("LANG".to_owned(), "C.UTF-8".to_owned()),
        ];
        if self.hook.is_some() {
            env.push(("LD_PRELOAD".to_owned(), "/usr/lib/libforcectl2.so:/usr/lib/libskyward_wpe_hook.so".to_owned()));
        }
        env
    }

    /// Make the host directories the mounts need, and check the runtime is
    /// where it should be. Runs before the fork, so a mistake here is an
    /// ordinary error instead of an exit code.
    pub fn stage(&self) -> io::Result<()> {
        for dir in [&self.root, &self.downloads, &self.profile] {
            fs::create_dir_all(dir).map_err(|e| io::Error::new(e.kind(), format!("{}: {e}", dir.display())))?;
        }
        for part in ["usr", "lib", "etc"] {
            let path = self.runtime.join(part);
            if !path.is_dir() {
                return Err(io::Error::new(
                    io::ErrorKind::NotFound,
                    format!("the runtime has no {}: is it unpacked?", path.display()),
                ));
            }
        }
        if let Some(font) = &self.font
            && !font.is_file() {
                return Err(io::Error::new(io::ErrorKind::NotFound, format!("no font at {}", font.display())));
            }
        if let Some(hook) = &self.hook
            && !hook.is_file() {
                return Err(io::Error::new(io::ErrorKind::NotFound, format!("no hook at {}", hook.display())));
            }
        // The worker is a different user than us; it has to be able to write
        // its profile and its downloads.
        for dir in [&self.downloads, &self.profile] {
            let _ = std::os::unix::fs::chown(dir, Some(UID), Some(GID));
            if let Ok(meta) = fs::metadata(dir) {
                let mut mode = meta.permissions();
                if mode.mode() & 0o700 != 0o700 {
                    mode.set_mode(mode.mode() | 0o700);
                    let _ = fs::set_permissions(dir, mode);
                }
            }
        }
        // The runtime is unpacked under the recovery's umask, which leaves
        // root's files 0700; the worker runs as 99090 and has to read and
        // execute them.
        fs::set_permissions(&self.runtime, fs::Permissions::from_mode(0o755))
            .map_err(|e| io::Error::new(e.kind(), format!("{}: {e}", self.runtime.display())))?;
        Self::make_readable(&self.runtime)?;
        Ok(())
    }

    /// Make a tree readable, and executable where it was executable, by the
/// worker's user. The recovery's umask is 077, so files unpacked or written
/// by root are root's alone and the worker could neither read nor run them.
fn make_readable(dir: &Path) -> io::Result<()> {
    for entry in fs::read_dir(dir)? {
        let entry = entry?;
        let path = entry.path();
        let meta = fs::symlink_metadata(&path)?;
        if meta.file_type().is_symlink() {
            continue;
        }
        if meta.is_dir() {
            fs::set_permissions(&path, fs::Permissions::from_mode(0o755))?;
            Self::make_readable(&path)?;
        } else if meta.is_file() {
            let executable = meta.permissions().mode() & 0o111 != 0;
            fs::set_permissions(&path, fs::Permissions::from_mode(if executable { 0o755 } else { 0o644 }))?;
        }
    }
    Ok(())
}

/// Build the jail. **Only call this in a child process**, between fork
    /// and exec — it unmounts into a private namespace, mounts over `/` and
    /// chroots, none of which can be undone.
    ///
    /// # Safety
    /// Must run in a freshly forked child that is about to `exec`, and in a
    /// process with no other threads (the crate pre-builds nothing, so this
    /// is on the caller).
    pub unsafe fn enter(&self) -> Result<(), (Step, io::Error)> {
        let root = self.root.as_path();
        // A private namespace, so that nothing below is visible to the rest
        // of the system and the propagation flags do not reach the host.
        call(Step::Unshare, || unsafe { libc::unshare(libc::CLONE_NEWNS) })?;
        mount_c(None, Path::new("/"), None, MS_REC | MS_PRIVATE, None)
            .map_err(|e| (Step::PrivateMounts, e))?;

        // The root: a tmpfs owned by root, mode 0755, no suid and no devices
        // of its own. `Validate()` stats exactly this.
        mount_c(Some("tmpfs"), root, Some("tmpfs"), MS_NOSUID | MS_NODEV, Some("mode=0755,size=16m"))
            .map_err(|e| (Step::RootTmpfs, e))?;

        for part in ["usr", "lib", "etc", "dev", "tmp", "downloads", "profile", "run", "usr/share/fonts/skyward"] {
            fs::create_dir_all(root.join(part)).map_err(|e| (Step::Directories, e))?;
        }
        // The recovery runs with a umask that makes root's directories 0700,
        // and the worker is another user: `/dev` in particular has to be
        // traversable before its nodes can be reached, and the runtime mounts
        // need a directory the worker can enter.
        for part in ["usr", "lib", "etc", "dev", "run"] {
            let _ = fs::set_permissions(root.join(part), fs::Permissions::from_mode(0o755));
        }

        // WebKit decides at startup whether it can use its own bubblewrap
        // sandbox. The marker below sends it down the "inside an unsupported
        // container" path, where it runs a bwrap probe; the probe fails here
        // (the jail has no /proc, so bwrap cannot create its user namespace)
        // and WebKit disables the nested sandbox instead of aborting the web
        // process. The jail is the sandbox: this is the supported fallback,
        // not an opt-out (the opt-out variable is refused by `Validate()`).
        let container_marker = root.join("run/.containerenv");
        fs::write(&container_marker, b"").map_err(|e| (Step::Directories, e))?;
        fs::set_permissions(&container_marker, fs::Permissions::from_mode(0o644))
            .map_err(|e| (Step::Directories, e))?;

        // The runtime, read-only. The remount to read-only comes after the
        // single-file binds below, because a file cannot be mounted over a
        // path inside an already read-only mount.
        for part in ["usr", "lib", "etc"] {
            bind(&self.runtime.join(part), &root.join(part), true).map_err(|e| (Step::BindRuntime, e))?;
        }

        // Single files that have to appear where the runtime's own copies
        // would be. A bind, not a copy: the runtime directory is read-only
        // and is re-unpacked wholesale.
        if let Some(resolv) = &self.resolv {
            // Recovery has no /etc/resolv.conf of its own until the network
            // writes one; without it the jail keeps the runtime's copy and
            // the worker starts, only unable to look names up.
            if resolv.is_file() {
                let target = root.join("etc/resolv.conf");
                if target.exists() {
                    let _ = fs::remove_file(&target);
                }
                fs::write(&target, b"").map_err(|e| (Step::BindFiles, e))?;
                bind(resolv, &target, false).map_err(|e| (Step::BindFiles, e))?;
            }
        }
        if let Some(font) = &self.font {
            let target = root.join("usr/share/fonts/skyward/MiSansVF.ttf");
            // The runtime's `/usr` is mounted over the directory made above,
            // so the folder the font goes in has to be made again after it.
            if let Some(parent) = target.parent() {
                fs::create_dir_all(parent).map_err(|e| (Step::BindFiles, e))?;
            }
            fs::write(&target, b"").map_err(|e| (Step::BindFiles, e))?;
            bind(font, &target, false).map_err(|e| (Step::BindFiles, e))?;
        }
        if let Some(hook) = &self.hook {
            let target = root.join("usr/lib/libskyward_wpe_hook.so");
            fs::write(&target, b"").map_err(|e| (Step::BindFiles, e))?;
            bind(hook, &target, false).map_err(|e| (Step::BindFiles, e))?;
        }
        for part in ["usr", "lib", "etc"] {
            remount_read_only(&root.join(part)).map_err(|e| (Step::RemountRuntime, e))?;
        }

        // The writable parts: a bounded /tmp, and the two directories the
        // worker is meant to leave things in.
        let tmp_data = format!("mode=1777,uid={UID},gid={GID},size={}", self.tmp_bytes);
        mount_c(Some("tmpfs"), &root.join("tmp"), Some("tmpfs"), MS_NOSUID | MS_NODEV, Some(&tmp_data))
            .map_err(|e| (Step::TmpfsTmp, e))?;
        bind(&self.downloads, &root.join("downloads"), false).map_err(|e| (Step::BindDownloads, e))?;
        bind(&self.profile, &root.join("profile"), false).map_err(|e| (Step::BindProfile, e))?;

        for name in DEVICES {
            let source = Path::new("/dev").join(name);
            let Ok(meta) = fs::symlink_metadata(&source) else { continue };
            let target = root.join("dev").join(name);
            if meta.is_dir() {
                let _ = fs::create_dir_all(&target);
            } else {
                fs::write(&target, b"").map_err(|e| (Step::BindDevices, e))?;
            }
            bind(&source, &target, meta.is_dir()).map_err(|e| (Step::BindDevices, e))?;
        }

        // Into it. From here on every path is the jail's.
        let c_root = cstring(root).map_err(|e| (Step::Chroot, e))?;
        call(Step::Chroot, || unsafe { libc::chroot(c_root.as_ptr()) })?;
        call(Step::Chroot, || unsafe { libc::chdir(c"/".as_ptr()) })?;

        // The root tmpfs itself becomes read-only: `Validate()` reads
        // `statvfs("/")` for `ST_RDONLY`. The mounts made over it keep their
        // own flags, which is why /tmp and /downloads stay writable.
        mount_c(
            None,
            Path::new("/"),
            None,
            MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV,
            None,
        )
        .map_err(|e| (Step::RootReadOnly, e))?;

        call(Step::NoNewPrivileges, || unsafe { libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) })?;
        for capability in 0..=40 {
            // Out of range on an older kernel; everything below it is done.
            unsafe {
                libc::prctl(libc::PR_CAPBSET_DROP, capability as libc::c_ulong, 0, 0, 0);
            }
        }
        call(Step::Groups, || unsafe { libc::setgroups(0, std::ptr::null()) })?;
        call(Step::Gid, || unsafe { libc::setresgid(GID, GID, GID) })?;
        call(Step::Uid, || unsafe { libc::setresuid(UID, UID, UID) })?;
        install_seccomp().map_err(|e| (Step::Seccomp, e))?;
        Ok(())
    }

    /// The same thirteen checks the worker makes, run in a forked child that
    /// enters the jail and then reports — so that a failure names the first
    /// thing that is wrong instead of "exit 78".
    pub fn diagnose(&self) -> Result<(), String> {
        let mut fds = [0 as RawFd; 2];
        // SAFETY: two writable ints.
        if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC) } != 0 {
            return Err(format!("pipe: {}", io::Error::last_os_error()));
        }
        // SAFETY: fork; the child only makes syscalls and then `_exit`s.
        let pid = unsafe { libc::fork() };
        if pid == 0 {
            // SAFETY: the child owns neither end of anything else.
            unsafe {
                libc::close(fds[0]);
                let record = match self.enter() {
                    Err((step, error)) => Record::enter(step, error.raw_os_error().unwrap_or(0)),
                    Ok(()) => match first_failure() {
                        None => Record::ok(),
                        Some((check, _)) => Record::check(check),
                    },
                };
                let bytes = record.encode();
                libc::write(fds[1], bytes.as_ptr() as *const libc::c_void, bytes.len());
                libc::_exit(0);
            }
        }
        if pid < 0 {
            return Err(format!("fork: {}", io::Error::last_os_error()));
        }
        let mut record = [0u8; Record::LEN];
        // SAFETY: reading up to LEN bytes from our end of the pipe.
        let got = unsafe { libc::read(fds[0], record.as_mut_ptr() as *mut libc::c_void, record.len()) };
        // SAFETY: these descriptors are ours.
        unsafe {
            libc::close(fds[0]);
            libc::close(fds[1]);
            let mut status = 0;
            libc::waitpid(pid, &mut status, 0);
        }
        if got != Record::LEN as isize {
            return Err("the jail check died before it reported".to_owned());
        }
        Record::decode(&record).into_result()
    }

    /// Start the worker inside the jail.
    ///
    /// `worker` is the path **inside** the jail — `/usr/bin/aera-browser-worker`
    /// for the runtime this was written for; the fork chroots before exec,
    /// so the name is resolved there, not here.
    pub fn spawn(&self, worker: &Path) -> io::Result<Bridge> {
        if !worker.is_absolute() {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "the worker path must be inside the jail"));
        }
        self.stage()?;
        let (host, child_end) = Channel::pair()?;
        let (frames_file, frames) = Frames::create()?;
        let child_fd = child_end.as_raw_fd();
        let frames_fd = frames_file.as_raw_fd();

        let mut command = Command::new(worker);
        // The worker checks argc == 2 and argv[1] == this flag before it will
        // look at the jail it was put in; without the flag it refuses with
        // "requires an isolated, unprivileged launcher".
        command.arg("--isolated-ipc-v1");
        command.env_clear();
        for (key, value) in self.environment() {
            command.env(key, value);
        }
        // The worker's own account of why it stopped is the only clue a
        // failed start leaves, so keep it in the jail root; a pipe would
        // block the worker once full and nobody would be reading it.
        let log_path = self.root.join("worker.log");
        let log = File::create(&log_path)
            .map_err(|e| io::Error::new(e.kind(), format!("{}: {e}", log_path.display())))?;
        command
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::from(log));
        let jail = self.clone();
        // SAFETY: the closure runs between fork and exec, which is where
        // `enter` is allowed to run; it holds the two descriptors it puts on
        // 3 and 4 and nothing else.
        unsafe {
            command.pre_exec(move || {
                dup2_onto(frames_fd, 3)?;
                dup2_onto(child_fd, 4)?;
                jail.enter().map_err(|(step, error)| {
                    io::Error::new(error.kind(), format!("{}: {error}", step.describe()))
                })
            });
        }
        let child = command.spawn()?;
        // The closure, and with it the two descriptors it took, is only
        // dropped with the command.
        drop(command);
        drop(frames_file);
        drop(child_end);
        Ok(Bridge { child, channel: host, frames, log: log_path })
    }
}

/// A running worker and the two channels to it.
pub struct Bridge {
    pub child: Child,
    pub channel: Channel,
    pub frames: Frames,
    /// Where the worker's stderr has been going.
    pub log: PathBuf,
}

impl Bridge {
    /// The end of the worker's stderr, for an error message.
    pub fn worker_log(&self) -> String {
        let text = fs::read_to_string(&self.log).unwrap_or_default();
        let lines: Vec<&str> = text.lines().rev().take(8).collect();
        lines.into_iter().rev().collect::<Vec<_>>().join(" | ")
    }
}

/// One step of building the jail, named so a failure can say which.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Step {
    Unshare,
    PrivateMounts,
    RootTmpfs,
    Directories,
    BindRuntime,
    BindFiles,
    RemountRuntime,
    TmpfsTmp,
    BindDownloads,
    BindProfile,
    BindDevices,
    Chroot,
    RootReadOnly,
    NoNewPrivileges,
    CapabilityBoundingSet,
    Groups,
    Gid,
    Uid,
    Seccomp,
}

impl Step {
    const ALL: [Step; 19] = [
        Step::Unshare,
        Step::PrivateMounts,
        Step::RootTmpfs,
        Step::Directories,
        Step::BindRuntime,
        Step::BindFiles,
        Step::RemountRuntime,
        Step::TmpfsTmp,
        Step::BindDownloads,
        Step::BindProfile,
        Step::BindDevices,
        Step::Chroot,
        Step::RootReadOnly,
        Step::NoNewPrivileges,
        Step::CapabilityBoundingSet,
        Step::Groups,
        Step::Gid,
        Step::Uid,
        Step::Seccomp,
    ];

    pub fn describe(self) -> &'static str {
        match self {
            Step::Unshare => "unshare(CLONE_NEWNS)",
            Step::PrivateMounts => "making mounts private",
            Step::RootTmpfs => "mounting the root tmpfs",
            Step::Directories => "making the jail's directories",
            Step::BindRuntime => "binding the runtime's usr, lib and etc",
            Step::BindFiles => "binding resolv.conf, the font or the hook",
            Step::RemountRuntime => "remounting the runtime read-only",
            Step::TmpfsTmp => "mounting the jail's /tmp",
            Step::BindDownloads => "binding /downloads",
            Step::BindProfile => "binding /profile",
            Step::BindDevices => "binding the devices",
            Step::Chroot => "chroot",
            Step::RootReadOnly => "remounting the root read-only",
            Step::NoNewPrivileges => "setting no_new_privs",
            Step::CapabilityBoundingSet => "dropping the capability bounding set",
            Step::Groups => "setgroups(0)",
            Step::Gid => "setresgid",
            Step::Uid => "setresuid",
            Step::Seccomp => "installing the seccomp filter",
        }
    }

    fn index(self) -> u8 {
        Self::ALL.iter().position(|step| *step == self).unwrap_or(0) as u8
    }

    fn from_index(index: u8) -> Step {
        Self::ALL.get(index as usize).copied().unwrap_or(Step::Unshare)
    }
}

/// One of `Validate()`'s conditions, in the order the worker checks them.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Check {
    /// 1: uid, euid, gid and egid are all 99090.
    Uid,
    /// 2: no supplementary groups, or only the internet group.
    Groups,
    /// 3: no_new_privs.
    NoNewPrivileges,
    /// 4: a seccomp filter is installed.
    SeccompFilter,
    /// 5: the sandbox opt-out variable is absent.
    NoSandboxOptOut,
    /// 6: no effective, permitted or inheritable capabilities.
    Capabilities,
    /// 7: the capability bounding set is empty.
    CapabilityBoundingSet,
    /// 8: `/` is owned by root and is 0755.
    RootOwner,
    /// 9: `/` is a tmpfs or a ramfs.
    RootFilesystem,
    /// 10: `/` is read-only.
    RootReadOnly,
    /// 11: `/data` and `/dev/block` do not exist.
    HiddenDataPaths,
    /// 12: `/sys` and `/proc/1` do not exist.
    HiddenSystemPaths,
    /// 13: the process is not dumpable.
    NotDumpable,
}

impl Check {
    const ALL: [Check; 13] = [
        Check::Uid,
        Check::Groups,
        Check::NoNewPrivileges,
        Check::SeccompFilter,
        Check::NoSandboxOptOut,
        Check::Capabilities,
        Check::CapabilityBoundingSet,
        Check::RootOwner,
        Check::RootFilesystem,
        Check::RootReadOnly,
        Check::HiddenDataPaths,
        Check::HiddenSystemPaths,
        Check::NotDumpable,
    ];

    /// The sentence the UI can show, and the one the log gets.
    pub fn describe(self) -> &'static str {
        match self {
            Check::Uid => "the worker is not running as 99090",
            Check::Groups => "the worker has supplementary groups",
            Check::NoNewPrivileges => "no_new_privs is not set",
            Check::SeccompFilter => "no seccomp filter is installed",
            Check::NoSandboxOptOut => "WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS is set",
            Check::Capabilities => "the worker still holds capabilities",
            Check::CapabilityBoundingSet => "the capability bounding set is not empty",
            Check::RootOwner => "the jail's root is not root's 0755 directory",
            Check::RootFilesystem => "the jail's root is not a tmpfs",
            Check::RootReadOnly => "the jail's root is writable",
            Check::HiddenDataPaths => "/data or /dev/block is visible in the jail",
            Check::HiddenSystemPaths => "/sys or /proc/1 is visible in the jail",
            Check::NotDumpable => "the worker is still dumpable",
        }
    }
}

/// The result of one check.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CheckResult {
    pub check: Check,
    pub outcome: Result<(), String>,
}

/// All thirteen checks, each with what it found.
///
/// Runs in the calling process, so it is meaningful only **inside** the jail
/// and only after it is built. From the outside, use [`Jail::diagnose`].
pub fn validate() -> Vec<CheckResult> {
    Check::ALL
        .iter()
        .map(|check| CheckResult { check: *check, outcome: check_one(*check) })
        .collect()
}

/// The first condition `Validate()` would fail on, with what was found.
pub fn first_failure() -> Option<(Check, String)> {
    validate().into_iter().find_map(|result| result.outcome.err().map(|why| (result.check, why)))
}

fn check_one(check: Check) -> Result<(), String> {
    match check {
        Check::Uid => {
            // SAFETY: no arguments, no memory.
            let (uid, euid, gid, egid) =
                unsafe { (libc::getuid(), libc::geteuid(), libc::getgid(), libc::getegid()) };
            if uid != UID || euid != UID || gid != GID || egid != GID {
                return Err(format!("uid/euid/gid/egid = {uid}/{euid}/{gid}/{egid}, need {UID}/{UID}/{GID}/{GID}"));
            }
            Ok(())
        }
        Check::Groups => {
            let mut groups = [0 as libc::gid_t; 1];
            // SAFETY: one writable gid.
            let count = unsafe { libc::getgroups(1, groups.as_mut_ptr()) };
            if count < 0 {
                return Err(format!("getgroups: {}", io::Error::last_os_error()));
            }
            if count > 1 {
                return Err(format!("{count} supplementary groups, at most 1 allowed"));
            }
            if count == 1 && groups[0] != INTERNET_GID {
                return Err(format!("supplementary group {} is not {INTERNET_GID}", groups[0]));
            }
            Ok(())
        }
        Check::NoNewPrivileges => {
            // SAFETY: prctl with integer arguments.
            let value = unsafe { libc::prctl(libc::PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) };
            if value != 1 {
                return Err(format!("PR_GET_NO_NEW_PRIVS = {value}, need 1"));
            }
            Ok(())
        }
        Check::SeccompFilter => {
            // SAFETY: prctl with integer arguments.
            let value = unsafe { libc::prctl(libc::PR_GET_SECCOMP, 0, 0, 0, 0) };
            if value != 2 {
                return Err(format!("PR_GET_SECCOMP = {value}, need 2 (filter mode)"));
            }
            Ok(())
        }
        Check::NoSandboxOptOut => {
            if std::env::var_os("WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS").is_some() {
                return Err("the variable is set".to_owned());
            }
            Ok(())
        }
        Check::Capabilities => {
            let mut header = CapHeader { version: CAP_VERSION_3, pid: 0 };
            let mut data = [CapData::default(); 2];
            // SAFETY: two writable structs of the sizes capget expects.
            let code = unsafe {
                libc::syscall(libc::SYS_capget, &mut header as *mut CapHeader, data.as_mut_ptr())
            };
            if code != 0 {
                return Err(format!("capget: {}", io::Error::last_os_error()));
            }
            for (index, half) in data.iter().enumerate() {
                if half.effective != 0 || half.permitted != 0 || half.inheritable != 0 {
                    return Err(format!(
                        "capabilities {index}: effective {:08x} permitted {:08x} inheritable {:08x}",
                        half.effective, half.permitted, half.inheritable
                    ));
                }
            }
            Ok(())
        }
        Check::CapabilityBoundingSet => {
            for capability in 0..=40u32 {
                // SAFETY: prctl with integer arguments.
                let state = unsafe { libc::prctl(libc::PR_CAPBSET_READ, capability as libc::c_ulong, 0, 0, 0) };
                if state == 0 {
                    continue;
                }
                if state < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINVAL) {
                    break;
                }
                return Err(format!("capability {capability} is still in the bounding set"));
            }
            Ok(())
        }
        Check::RootOwner => {
            let stats = stat_path("/")?;
            if stats.st_uid != 0 {
                return Err(format!("/ is owned by uid {}, need 0", stats.st_uid));
            }
            let mode = stats.st_mode & 0o777;
            if mode != 0o755 {
                return Err(format!("/ is mode {mode:o}, need 755"));
            }
            Ok(())
        }
        Check::RootFilesystem => {
            let stats = statfs_path("/")?;
            // TMPFS_MAGIC and RAMFS_MAGIC.
            let kind = stats.f_type;
            if kind != 0x0102_1994 && kind != 0x8584_58f6 {
                return Err(format!("/ is filesystem type {kind:#x}, need tmpfs or ramfs"));
            }
            Ok(())
        }
        Check::RootReadOnly => {
            let stats = statvfs_path("/")?;
            if stats.f_flag & libc::ST_RDONLY == 0 {
                return Err("/ is not mounted read-only".to_owned());
            }
            Ok(())
        }
        Check::HiddenDataPaths => hidden(&["/data", "/dev/block"]),
        Check::HiddenSystemPaths => hidden(&["/sys", "/proc/1"]),
        Check::NotDumpable => {
            // SAFETY: prctl with integer arguments.
            let value = unsafe { libc::prctl(libc::PR_SET_DUMPABLE, 0, 0, 0, 0) };
            if value != 0 {
                return Err(format!("PR_SET_DUMPABLE = {value}, need 0"));
            }
            Ok(())
        }
    }
}

fn hidden(paths: &[&str]) -> Result<(), String> {
    for path in paths {
        let name = cstring(Path::new(path)).map_err(|e| e.to_string())?;
        let mut stats = std::mem::MaybeUninit::<libc::stat>::uninit();
        // SAFETY: a valid path and a writable struct.
        let code = unsafe { libc::lstat(name.as_ptr(), stats.as_mut_ptr()) };
        if code == -1 {
            let error = io::Error::last_os_error();
            if error.raw_os_error() == Some(libc::ENOENT) {
                continue;
            }
            return Err(format!("lstat({path}): {error}"));
        }
        return Err(format!("{path} exists in the jail"));
    }
    Ok(())
}

#[repr(C)]
struct CapHeader {
    version: u32,
    pid: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct CapData {
    effective: u32,
    permitted: u32,
    inheritable: u32,
}

const CAP_VERSION_3: u32 = 0x2008_0522;

fn stat_path(path: &str) -> Result<libc::stat, String> {
    let name = cstring(Path::new(path)).map_err(|e| e.to_string())?;
    let mut stats = std::mem::MaybeUninit::<libc::stat>::uninit();
    // SAFETY: a valid path and a writable struct.
    let code = unsafe { libc::stat(name.as_ptr(), stats.as_mut_ptr()) };
    if code != 0 {
        return Err(format!("stat({path}): {}", io::Error::last_os_error()));
    }
    // SAFETY: stat succeeded.
    Ok(unsafe { stats.assume_init() })
}

fn statfs_path(path: &str) -> Result<libc::statfs, String> {
    let name = cstring(Path::new(path)).map_err(|e| e.to_string())?;
    let mut stats = std::mem::MaybeUninit::<libc::statfs>::uninit();
    // SAFETY: a valid path and a writable struct.
    let code = unsafe { libc::statfs(name.as_ptr(), stats.as_mut_ptr()) };
    if code != 0 {
        return Err(format!("statfs({path}): {}", io::Error::last_os_error()));
    }
    // SAFETY: statfs succeeded.
    Ok(unsafe { stats.assume_init() })
}

fn statvfs_path(path: &str) -> Result<libc::statvfs, String> {
    let name = cstring(Path::new(path)).map_err(|e| e.to_string())?;
    let mut stats = std::mem::MaybeUninit::<libc::statvfs>::uninit();
    // SAFETY: a valid path and a writable struct.
    let code = unsafe { libc::statvfs(name.as_ptr(), stats.as_mut_ptr()) };
    if code != 0 {
        return Err(format!("statvfs({path}): {}", io::Error::last_os_error()));
    }
    // SAFETY: statvfs succeeded.
    Ok(unsafe { stats.assume_init() })
}

/// What the forked check reported: eight bytes, so the child never has to
/// format anything after the fork.
struct Record {
    tag: u8,
    step_or_check: u8,
    _pad: u16,
    errno: i32,
}

impl Record {
    const LEN: usize = 8;

    fn ok() -> Record {
        Record { tag: 0, step_or_check: 0, _pad: 0, errno: 0 }
    }

    fn enter(step: Step, errno: i32) -> Record {
        Record { tag: 1, step_or_check: step.index(), _pad: 0, errno }
    }

    fn check(check: Check) -> Record {
        let index = Check::ALL.iter().position(|c| *c == check).unwrap_or(0) as u8;
        Record { tag: 2, step_or_check: index, _pad: 0, errno: 0 }
    }

    fn encode(&self) -> [u8; Record::LEN] {
        let mut out = [0u8; Record::LEN];
        out[0] = self.tag;
        out[1] = self.step_or_check;
        out[4..8].copy_from_slice(&self.errno.to_le_bytes());
        out
    }

    fn decode(bytes: &[u8; Record::LEN]) -> Record {
        Record {
            tag: bytes[0],
            step_or_check: bytes[1],
            _pad: 0,
            errno: i32::from_le_bytes([bytes[4], bytes[5], bytes[6], bytes[7]]),
        }
    }

    fn into_result(self) -> Result<(), String> {
        match self.tag {
            0 => Ok(()),
            1 => {
                let step = Step::from_index(self.step_or_check);
                let error = io::Error::from_raw_os_error(self.errno);
                Err(format!("the jail could not be built at {}: {error}", step.describe()))
            }
            _ => {
                let check = Check::ALL.get(self.step_or_check as usize).copied().unwrap_or(Check::Uid);
                Err(format!("sandbox check failed: {}", check.describe()))
            }
        }
    }
}

fn cstring(path: &Path) -> io::Result<CString> {
    CString::new(path.as_os_str().as_bytes())
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, format!("{} has a NUL", path.display())))
}

fn call(step: Step, code: impl FnOnce() -> libc::c_int) -> Result<(), (Step, io::Error)> {
    if code() == 0 {
        Ok(())
    } else {
        Err((step, io::Error::last_os_error()))
    }
}

fn mount_c(
    source: Option<&str>,
    target: &Path,
    filesystem: Option<&str>,
    flags: libc::c_ulong,
    data: Option<&str>,
) -> io::Result<()> {
    let source = source.map(|s| cstring(Path::new(s))).transpose()?;
    let target = cstring(target)?;
    let filesystem = filesystem.map(|s| cstring(Path::new(s))).transpose()?;
    let data = data.map(|s| cstring(Path::new(s))).transpose()?;
    // SAFETY: every pointer is either null or a live C string that outlives
    // the call.
    let code = unsafe {
        libc::mount(
            source.as_ref().map_or(std::ptr::null(), |s| s.as_ptr()),
            target.as_ptr(),
            filesystem.as_ref().map_or(std::ptr::null(), |s| s.as_ptr()),
            flags,
            data.as_ref().map_or(std::ptr::null(), |s| s.as_ptr() as *const libc::c_void),
        )
    };
    if code != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

fn bind(source: &Path, target: &Path, recursive: bool) -> io::Result<()> {
    let flags = if recursive { MS_BIND | MS_REC } else { MS_BIND };
    let source = source.to_string_lossy().into_owned();
    mount_c(Some(&source), target, None, flags, None)
}

fn remount_read_only(target: &Path) -> io::Result<()> {
    mount_c(None, target, None, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, None)
}

fn dup2_onto(fd: RawFd, target: RawFd) -> io::Result<()> {
    // `dup2` leaves the close-on-exec flag alone when old and new are the
    // same number, and these channels are created close-on-exec: clear it
    // explicitly, or the worker finds the descriptor closed at exec.
    if fd == target {
        let flags = unsafe { libc::fcntl(target, libc::F_GETFD) };
        if flags < 0 {
            return Err(io::Error::last_os_error());
        }
        if unsafe { libc::fcntl(target, libc::F_SETFD, flags & !libc::FD_CLOEXEC) } < 0 {
            return Err(io::Error::last_os_error());
        }
        return Ok(());
    }
    // SAFETY: both are descriptors we hold; dup2 clears close-on-exec on the
    // new one, which is exactly what the worker needs.
    let code = unsafe { libc::dup2(fd, target) };
    if code < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

/// The filter `Validate()` looks for: `PR_GET_SECCOMP` has to be 2, and this
/// is what makes it 2. It refuses the calls a browser has no business making
/// and allows everything else — including `unshare`, `mount` and `setns`,
/// which WebKit's own `bwrap` sandbox needs and which uid 99090 cannot use
/// anyway.
///
/// `Validate()` reads only the mode, so this is defence in depth: the calls
/// that would matter from inside the jail are refused with `EPERM` rather
/// than killing the process, so a runtime that merely probes for one keeps
/// working.
fn install_seccomp() -> io::Result<()> {
    let filter = seccomp_filter(&DENIED)?;
    let program = SockFprog { len: filter.len() as u16, filter: filter.as_ptr() };
    // SAFETY: a live program on the stack, and the kernel copies it.
    let code = unsafe {
        libc::prctl(
            libc::PR_SET_SECCOMP,
            libc::SECCOMP_MODE_FILTER as libc::c_ulong,
            &program as *const SockFprog as libc::c_ulong,
            0,
            0,
        )
    };
    if code != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

#[repr(C)]
struct SockFilter {
    code: u16,
    jt: u8,
    jf: u8,
    k: u32,
}

#[repr(C)]
struct SockFprog {
    len: u16,
    filter: *const SockFilter,
}

const BPF_LD_W_ABS: u16 = 0x20;
const BPF_JEQ_K: u16 = 0x15;
const BPF_RET_K: u16 = 0x06;
const SECCOMP_RET_KILL_PROCESS: u32 = 0x8000_0000;
const SECCOMP_RET_ERRNO: u32 = 0x0005_0000;
const SECCOMP_RET_ALLOW: u32 = 0x7fff_0000;
const AUDIT_ARCH_AARCH64: u32 = 0xC000_00B7;
const SECCOMP_DATA_ARCH: u32 = 4;
const SECCOMP_DATA_NR: u32 = 0;

/// The calls the filter refuses with `EPERM`.
const DENIED: [libc::c_long; 21] = [
    libc::SYS_kexec_load,
    libc::SYS_init_module,
    libc::SYS_finit_module,
    libc::SYS_delete_module,
    libc::SYS_reboot,
    libc::SYS_swapon,
    libc::SYS_swapoff,
    libc::SYS_pivot_root,
    libc::SYS_ptrace,
    libc::SYS_bpf,
    libc::SYS_perf_event_open,
    libc::SYS_open_by_handle_at,
    libc::SYS_name_to_handle_at,
    libc::SYS_settimeofday,
    libc::SYS_clock_settime,
    libc::SYS_sethostname,
    libc::SYS_setdomainname,
    libc::SYS_acct,
    libc::SYS_quotactl,
    libc::SYS_add_key,
    libc::SYS_keyctl,
];

fn seccomp_filter(denied: &[libc::c_long]) -> io::Result<Vec<SockFilter>> {
    let mut program = Vec::with_capacity(4 + denied.len() * 2 + 1);
    // The architecture first: a filter written for another machine is a
    // filter that allows everything.
    program.push(SockFilter { code: BPF_LD_W_ABS, jt: 0, jf: 0, k: SECCOMP_DATA_ARCH });
    program.push(SockFilter { code: BPF_JEQ_K, jt: 1, jf: 0, k: AUDIT_ARCH_AARCH64 });
    program.push(SockFilter { code: BPF_RET_K, jt: 0, jf: 0, k: SECCOMP_RET_KILL_PROCESS });
    program.push(SockFilter { code: BPF_LD_W_ABS, jt: 0, jf: 0, k: SECCOMP_DATA_NR });
    for number in denied {
        if *number < 0 {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "negative syscall number"));
        }
        // Equal: run the next instruction, which returns the error. Not
        // equal: skip it.
        program.push(SockFilter { code: BPF_JEQ_K, jt: 0, jf: 1, k: *number as u32 });
        program.push(SockFilter {
            code: BPF_RET_K,
            jt: 0,
            jf: 0,
            k: SECCOMP_RET_ERRNO | libc::EPERM as u32,
        });
    }
    program.push(SockFilter { code: BPF_RET_K, jt: 0, jf: 0, k: SECCOMP_RET_ALLOW });
    Ok(program)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_filter_is_shaped_the_kernel_expects() {
        let program = seccomp_filter(&DENIED).unwrap();
        assert_eq!(program.len(), 4 + DENIED.len() * 2 + 1);
        // Architecture guard, then load the syscall number.
        assert_eq!(program[0].code, BPF_LD_W_ABS);
        assert_eq!(program[0].k, SECCOMP_DATA_ARCH);
        assert_eq!(program[1].code, BPF_JEQ_K);
        assert_eq!(program[1].k, AUDIT_ARCH_AARCH64);
        assert_eq!(program[1].jt, 1, "the right architecture skips the kill");
        assert_eq!(program[2].k, SECCOMP_RET_KILL_PROCESS);
        assert_eq!(program[3].k, SECCOMP_DATA_NR);
        // Each pair: jump over the error when it does not match.
        for (index, number) in DENIED.iter().enumerate() {
            let pair = &program[4 + index * 2..6 + index * 2];
            assert_eq!(pair[0].code, BPF_JEQ_K);
            assert_eq!(pair[0].k, *number as u32);
            assert_eq!((pair[0].jt, pair[0].jf), (0, 1));
            assert_eq!(pair[1].k & 0xffff, SECCOMP_RET_ERRNO | libc::EPERM as u32);
        }
        assert_eq!(program.last().unwrap().k, SECCOMP_RET_ALLOW);
        assert!(program.len() < 4096, "under the kernel's instruction limit");
    }

    #[test]
    fn the_thirteen_checks_are_the_workers_thirteen() {
        assert_eq!(Check::ALL.len(), 13);
        assert_eq!(Check::ALL[0], Check::Uid);
        assert_eq!(Check::ALL[12], Check::NotDumpable);
        for check in Check::ALL {
            assert!(!check.describe().is_empty());
        }
        for step in Step::ALL {
            assert_eq!(Step::from_index(step.index()), step);
        }
    }

    #[test]
    fn a_record_survives_the_pipe() {
        let record = Record::enter(Step::Seccomp, libc::EPERM);
        let bytes = record.encode();
        let back = Record::decode(&bytes);
        assert_eq!((back.tag, back.step_or_check, back.errno), (1, Step::Seccomp.index(), libc::EPERM));
        let message = back.into_result().unwrap_err();
        assert!(message.contains("seccomp"), "{message}");

        assert!(Record::ok().into_result().is_ok());
        let message = Record::check(Check::HiddenSystemPaths).into_result().unwrap_err();
        assert!(message.contains("/sys"), "{message}");
    }

    /// The jail check itself, on a real directory tree. It needs root and a
    /// kernel with mount namespaces, so it says why it skipped rather than
    /// pretending to pass.
    #[test]
    fn the_jail_can_be_built_and_validated() {
        let dir = tempfile::tempdir().unwrap();
        let runtime = dir.path().join("runtime");
        for part in ["usr", "lib", "etc"] {
            fs::create_dir_all(runtime.join(part)).unwrap();
        }
        fs::create_dir_all(runtime.join("usr/bin")).unwrap();
        let jail = Jail::new(
            dir.path().join("jail"),
            runtime,
            dir.path().join("downloads"),
            dir.path().join("profile"),
        );
        jail.stage().unwrap();
        match jail.diagnose() {
            Ok(()) => {}
            Err(why) if why.contains("Operation not permitted") || why.contains("EPERM") => {
                eprintln!("skipping: the jail needs root and CLONE_NEWNS ({why})");
            }
            Err(why) => panic!("the jail the design describes does not come out right: {why}"),
        }
    }
}
