//! The host side of the AERA WPE browser: start the worker in a jail, feed it
//! a shared frame buffer, and turn its messages into something a UI can draw.
//!
//! The worker is a separate program — `aera-browser-worker` out of the
//! runtime the [`runtime`] module installs — which does the WebKit work in
//! its own process and its own mount namespace. Nothing in this crate links
//! against WebKit, and nothing here runs on the UI thread for longer than one
//! message at a time.
//!
//! ```no_run
//! use std::time::Duration;
//! use skyward_browser::{Browser, Config, Out};
//!
//! let mut browser = Browser::open(&Config::new("/data/skyward/autobrowser/rootfs")).unwrap();
//! browser.send(Out::Open("aera://start".into())).unwrap();
//! loop {
//!     for event in browser.poll(Duration::from_millis(16)).unwrap() {
//!         // draw `browser.frame(sequence)` when the event is a frame
//!         println!("{event:?}");
//!     }
//! }
//! ```
//!
//! # Threads
//!
//! One: the thread that calls [`Browser::poll`]. The worker sends at most one
//! message per event loop turn and its socket has room for a thousand, but a
//! frame is only published once the previous one is acknowledged, so the loop
//! should not go longer than a frame time (16 ms) without polling or the page
//! stops painting.
//!
//! # What is not here
//!
//! Drawing. [`Browser::frame`] hands out the pixels of one frame — 1080×2100
//! ARGB8888, top-down — and the UI blits them; see `docs/browser.md` for the
//! `blit_argb` that needs to exist for that to be cheap.

#[cfg(unix)]
pub mod channel;
pub mod download;
pub mod protocol;
pub mod runtime;
#[cfg(unix)]
pub mod sandbox;

use std::path::{Path, PathBuf};
use std::time::Duration;

pub use protocol::{CookiePolicy, Download, DownloadStage, In, Kind, Message, Out, Touch};
pub use runtime::Summary;

/// What went wrong, and whether trying again could help.
#[derive(Debug)]
pub enum Error {
    /// The filesystem or the process: a missing runtime, a failed fork.
    Io(std::io::Error),
    /// Unpacking or checking the runtime.
    Runtime(anyhow::Error),
    /// The worker said something that is not a valid message, or closed the
    /// socket, or exited.
    Worker(String),
    /// The worker did not answer in the time given.
    Timeout,
    /// Something was asked of a browser that has already closed.
    Closed,
}

impl std::fmt::Display for Error {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Error::Io(error) => write!(formatter, "{error}"),
            Error::Runtime(error) => write!(formatter, "{error:#}"),
            Error::Worker(why) => write!(formatter, "the browser worker: {why}"),
            Error::Timeout => write!(formatter, "the browser worker did not answer"),
            Error::Closed => write!(formatter, "the browser is closed"),
        }
    }
}

impl std::error::Error for Error {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Error::Io(error) => Some(error),
            Error::Runtime(error) => Some(error.as_ref()),
            _ => None,
        }
    }
}

impl From<std::io::Error> for Error {
    fn from(error: std::io::Error) -> Error {
        Error::Io(error)
    }
}

/// Where everything lives. All paths are the host's, except [`Config::worker`],
/// which is the path **inside** the jail.
#[derive(Clone, Debug)]
pub struct Config {
    /// The unpacked runtime: the jail binds its `usr`, `lib` and `etc`.
    pub runtime: PathBuf,
    /// The worker, named the way it will be after the chroot.
    pub worker: PathBuf,
    /// An empty directory of ours to build the jail's root in. Reused.
    pub jail: PathBuf,
    /// Where the page's downloads go; bound at `/downloads`.
    pub downloads: PathBuf,
    /// Cookies and caches; bound at `/profile`.
    pub profile: PathBuf,
    /// A font for the pages that ask for one; bound into `/usr/share/fonts`.
    pub font: Option<PathBuf>,
    /// `resolv.conf` for the pages that ask for one.
    pub resolv: Option<PathBuf>,
    /// A hook library, if the build has one.
    pub hook: Option<PathBuf>,
    /// Run the thirteen sandbox checks in a forked child before starting the
    /// worker, and refuse to start if they fail. On by default: without it a
    /// broken jail is an exit code 78 with no explanation.
    pub diagnose: bool,
}

impl Config {
    /// The ordinary configuration: a runtime directory, and the rest derived
    /// from it the way the design puts them.
    pub fn new(runtime: impl Into<PathBuf>) -> Config {
        let runtime = runtime.into();
        let base = runtime.parent().map(Path::to_path_buf).unwrap_or_else(|| runtime.clone());
        Config {
            worker: PathBuf::from("/usr/bin/aera-browser-worker"),
            jail: base.join("jail"),
            downloads: PathBuf::from("/sdcard/Download/Skyward"),
            profile: base.join("profile"),
            runtime,
            font: None,
            resolv: Some(PathBuf::from("/etc/resolv.conf")),
            hook: None,
            diagnose: true,
        }
    }

    /// Put the font and the hook in place, if this build has them.
    pub fn with_font(mut self, font: impl Into<PathBuf>) -> Config {
        self.font = Some(font.into());
        self
    }

    /// See [`Config::font`].
    pub fn with_hook(mut self, hook: impl Into<PathBuf>) -> Config {
        self.hook = Some(hook.into());
        self
    }

    /// Do not run the sandbox checks first. Only for a machine where the
    /// worker's own `Validate()` still runs.
    pub fn without_diagnosis(mut self) -> Config {
        self.diagnose = false;
        self
    }
}

/// What the worker has to say.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Event {
    /// A frame is in the shared buffer under `sequence`; read it with
    /// [`Browser::frame`]. It has already been acknowledged, so the worker
    /// will paint the next one.
    Frame {
        /// Which frame: the slot is `sequence % 2`, and the same number has to
        /// go back in an acknowledgement, which [`Browser::poll`] does.
        sequence: u32,
    },
    /// Loading progress, and where the page can go.
    Status {
        /// 0 to 100.
        progress: u8,
        /// Whether there is history behind this page.
        can_back: bool,
        /// Whether there is history ahead of it.
        can_forward: bool,
        /// The page's address.
        uri: String,
    },
    /// The page failed to load, or the runtime did.
    Error(String),
    /// The page wants a keyboard, or is done with one.
    Keyboard {
        /// Whether to show it.
        show: bool,
        /// What for; the worker's own number, 0 when it does not say.
        purpose: u32,
    },
    /// A download started, moved, finished or died.
    Download(Download),
    /// The worker cleared what it was asked to clear.
    Cleared(Result<(), String>),
    /// The worker is gone, and why.
    Closed {
        /// The exit code, or what the worker said before it went.
        reason: Option<String>,
    },
}

/// The state a UI keeps, as the worker last reported it.
#[derive(Clone, Debug, Default)]
pub struct State {
    /// 0 to 100.
    pub progress: u8,
    pub can_back: bool,
    pub can_forward: bool,
    /// The page's address.
    pub uri: String,
    /// Whether a text field wants the keyboard.
    pub keyboard: bool,
    /// What for: 0 is not known, the rest are the worker's own purposes.
    pub keyboard_purpose: u32,
    /// Downloads, in the order they started.
    pub downloads: Vec<Download>,
}

impl State {
    /// Fold one event into the state. `poll` does this for every batch; a UI
    /// that keeps its own copy can too.
    #[cfg_attr(not(unix), allow(dead_code))]
    pub fn apply(&mut self, event: &Event) {
        match event {
            Event::Status { progress, can_back, can_forward, uri } => {
                self.progress = *progress;
                self.can_back = *can_back;
                self.can_forward = *can_forward;
                self.uri.clone_from(uri);
            }
            Event::Keyboard { show, purpose } => {
                self.keyboard = *show;
                self.keyboard_purpose = *purpose;
            }
            Event::Download(download) => {
                match self.downloads.iter_mut().find(|known| known.id == download.id) {
                    Some(known) => *known = download.clone(),
                    None => self.downloads.push(download.clone()),
                }
            }
            _ => {}
        }
    }
}

/// The browser: the worker, the socket and the frames.
///
/// Opening it forks the worker into its jail; dropping it closes the worker.
#[cfg(unix)]
pub struct Browser {
    bridge: sandbox::Bridge,
    state: State,
    /// Our own message numbering. The worker's frames have their own.
    sequence: u32,
    closed: Option<String>,
}

#[cfg(unix)]
impl Browser {
    /// Start the worker in its jail.
    ///
    /// With [`Config::diagnose`] set, this forks a child that builds the jail
    /// and runs the worker's own thirteen checks in it first; a failure comes
    /// back as the reason, not as exit 78 later.
    pub fn open(config: &Config) -> Result<Browser, Error> {
        let jail = sandbox::Jail {
            root: config.jail.clone(),
            runtime: config.runtime.clone(),
            downloads: config.downloads.clone(),
            profile: config.profile.clone(),
            font: config.font.clone(),
            resolv: config.resolv.clone(),
            hook: config.hook.clone(),
            tmp_bytes: sandbox::TMP_BYTES,
        };
        // The jail's root has to exist before the namespace is entered:
        // `enter` mounts the root tmpfs over it, and mount answers ENOENT for
        // a mount point that is not there yet.
        jail.stage()
            .map_err(|e| Error::Worker(format!("the jail is not usable: {e}")))?;
        if config.diagnose {
            jail.diagnose().map_err(|why| Error::Worker(format!("the jail is not usable: {why}")))?;
        }
        let bridge = jail.spawn(&config.worker)?;
        Ok(Browser { bridge, state: State::default(), sequence: 1, closed: None })
    }

    /// One turn of the message loop: at most `timeout` waiting, then every
    /// message the worker has sent.
    ///
    /// Frames are acknowledged here, which is what lets the worker paint the
    /// next one — a caller that never polls gets one frame and then a still
    /// picture, by design.
    pub fn poll(&mut self, timeout: Duration) -> Result<Vec<Event>, Error> {
        let mut events = Vec::new();
        if let Some(reason) = &self.closed {
            return Err(Error::Worker(reason.clone()));
        }
        if !self.bridge.channel.wait(timeout)? {
            self.check_exit(&mut events)?;
            return Ok(events);
        }
        let mut buffer = [0u8; protocol::MESSAGE_BYTES];
        loop {
            let received = match self.bridge.channel.try_recv(&mut buffer) {
                Ok(Some(received)) => received,
                Ok(None) => break,
                Err(error) if error.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(error) if error.kind() == std::io::ErrorKind::ConnectionReset => {
                    // The worker went away without reading everything it was
                    // sent; the status and its stderr say why.
                    let status = self.bridge.child.wait();
                    let log = self.bridge.worker_log();
                    let mut why = match status {
                        Ok(status) => format!("the worker exited with {status}"),
                        Err(error) => format!("the worker could not be waited for: {error}"),
                    };
                    if !log.is_empty() {
                        why.push_str(": ");
                        why.push_str(&log);
                    }
                    return Err(Error::Worker(why));
                }
                Err(error) => return Err(Error::Io(error)),
            };
            if received != protocol::MESSAGE_BYTES {
                return Err(Error::Worker(format!(
                    "a {received}-byte message where {} were expected",
                    protocol::MESSAGE_BYTES
                )));
            }
            let message = Message::decode(&buffer[..received])
                .ok_or_else(|| Error::Worker("a message with the wrong magic".to_owned()))?;
            let Some(message) = In::from_message(&message) else { continue };
            match message {
                In::Frame { sequence, .. } => {
                    // The worker holds its next frame until this arrives with
                    // exactly the sequence it sent.
                    self.send_raw(Out::Ack(sequence))?;
                    events.push(Event::Frame { sequence });
                }
                In::Status { progress, can_back, can_forward, uri } => {
                    events.push(Event::Status { progress, can_back, can_forward, uri })
                }
                In::Error { message } => events.push(Event::Error(message)),
                In::Keyboard { show, purpose } => events.push(Event::Keyboard { show, purpose }),
                In::Download(download) => events.push(Event::Download(download)),
                In::DataCleared(result) => events.push(Event::Cleared(result)),
            }
        }
        for event in &events {
            self.state.apply(event);
        }
        self.check_exit(&mut events)?;
        Ok(events)
    }

    /// The pixels of `sequence`'s frame: 1080 × 2100, ARGB8888, 9,072,000
    /// bytes, rows top-down.
    ///
    /// The borrow lasts as long as this browser, so the UI must copy or draw
    /// before the next poll — the worker will reuse the slot.
    pub fn frame(&self, sequence: u32) -> &[u8] {
        self.bridge.frames.slot(sequence)
    }

    /// The width and height of a frame, in pixels.
    pub fn frame_size(&self) -> (u32, u32) {
        (protocol::W as u32, protocol::H as u32)
    }

    /// The socket the worker answers on. It is readable when there is a
    /// message, so a loop that waits on more than one thing can add it and
    /// wake on frames instead of polling on a timer.
    pub fn fd(&self) -> i32 {
        self.bridge.channel.as_raw_fd()
    }

    /// Ask the worker for something.
    pub fn send(&mut self, out: Out) -> Result<(), Error> {
        if let Out::Close = out {
            self.send_raw(out)?;
            self.closed = Some("closed by request".to_owned());
            return Ok(());
        }
        self.send_raw(out)
    }

    /// The last reported state.
    pub fn state(&self) -> &State {
        &self.state
    }

    /// The worker's process id, for a log line.
    pub fn pid(&self) -> u32 {
        self.bridge.child.id()
    }

    /// Whether the worker is still running.
    pub fn is_running(&mut self) -> bool {
        matches!(self.bridge.child.try_wait(), Ok(None))
    }

    /// Stop the worker: close politely, then kill if it does not go.
    ///
    /// Idempotent, and also done on drop.
    pub fn shutdown(&mut self) {
        if self.closed.is_some() {
            return;
        }
        let _ = self.send_raw(Out::Close);
        let deadline = std::time::Instant::now() + Duration::from_millis(500);
        while std::time::Instant::now() < deadline {
            match self.bridge.child.try_wait() {
                Ok(Some(_)) => break,
                Ok(None) => std::thread::sleep(Duration::from_millis(10)),
                Err(_) => break,
            }
        }
        let _ = self.bridge.child.kill();
        let _ = self.bridge.child.wait();
        self.closed = Some("closed".to_owned());
    }

    /// Stop the worker and give up the handle.
    ///
    /// The same as [`Browser::shutdown`] but consumes the browser, for a call
    /// site that is finished with it.
    pub fn close(mut self) -> Result<(), Error> {
        self.shutdown();
        Ok(())
    }

    fn send_raw(&mut self, out: Out) -> Result<(), Error> {
        let Some(mut message) = out.message() else { return Ok(()) };
        if message.sequence == 0 {
            message.sequence = self.sequence;
            self.sequence = self.sequence.wrapping_add(1).max(1);
        }
        let bytes = message.encode();
        self.bridge.channel.send(&bytes)?;
        Ok(())
    }

    fn check_exit(&mut self, events: &mut Vec<Event>) -> Result<(), Error> {
        if self.closed.is_some() {
            return Ok(());
        }
        match self.bridge.child.try_wait() {
            Ok(Some(status)) => {
                let mut reason = if status.code() == Some(78) {
                    "the worker refused its sandbox (exit 78)".to_owned()
                } else {
                    format!("the worker exited with {status}")
                };
                let log = self.bridge.worker_log();
                if !log.is_empty() {
                    reason.push_str(": ");
                    reason.push_str(&log);
                }
                self.closed = Some(reason.clone());
                events.push(Event::Closed { reason: Some(reason) });
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(error) => Err(Error::Io(error)),
        }
    }
}

#[cfg(unix)]
impl Drop for Browser {
    fn drop(&mut self) {
        self.shutdown();
    }
}

/// A browser that cannot exist on this host: the crate still builds and its
/// parser tests still run, but there is no worker to start.
#[cfg(not(unix))]
pub struct Browser {
    _sealed: (),
}

#[cfg(not(unix))]
impl Browser {
    /// Always [`Error::Io`]: the jail needs mount namespaces, which this
    /// host does not have.
    pub fn open(_config: &Config) -> Result<Browser, Error> {
        Err(Error::Io(std::io::Error::new(
            std::io::ErrorKind::Unsupported,
            "the AERA browser worker needs a Linux host",
        )))
    }

    /// Always [`Error::Io`].
    pub fn poll(&mut self, _timeout: Duration) -> Result<Vec<Event>, Error> {
        Err(Error::Io(std::io::Error::new(std::io::ErrorKind::Unsupported, "no worker")))
    }

    /// Always an empty slice.
    pub fn frame(&self, _sequence: u32) -> &[u8] {
        &[]
    }

    /// The design's frame size, which does not depend on the host.
    pub fn frame_size(&self) -> (u32, u32) {
        (protocol::W as u32, protocol::H as u32)
    }

    /// Always [`Error::Io`].
    pub fn send(&mut self, _out: Out) -> Result<(), Error> {
        Err(Error::Io(std::io::Error::new(std::io::ErrorKind::Unsupported, "no worker")))
    }

    /// Always the initial state.
    pub fn state(&self) -> &State {
        static STATE: State = State {
            progress: 0,
            can_back: false,
            can_forward: false,
            uri: String::new(),
            keyboard: false,
            keyboard_purpose: 0,
            downloads: Vec::new(),
        };
        &STATE
    }

    /// Always zero.
    pub fn pid(&self) -> u32 {
        0
    }

    /// Always false.
    pub fn is_running(&mut self) -> bool {
        false
    }

    /// Nothing to stop.
    pub fn shutdown(&mut self) {}

    /// Nothing to stop.
    pub fn close(self) -> Result<(), Error> {
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_config_is_derived_from_the_runtime() {
        let config = Config::new("/data/skyward/autobrowser/rootfs");
        assert_eq!(config.worker, Path::new("/usr/bin/aera-browser-worker"));
        assert_eq!(config.profile, Path::new("/data/skyward/autobrowser/profile"));
        assert_eq!(config.jail, Path::new("/data/skyward/autobrowser/jail"));
        assert!(config.diagnose);

        let config = config.with_font("/system/fonts/x.ttf").with_hook("/system/lib/x.so");
        assert_eq!(config.font.as_deref(), Some(Path::new("/system/fonts/x.ttf")));
        assert_eq!(config.hook.as_deref(), Some(Path::new("/system/lib/x.so")));
        assert!(!config.without_diagnosis().diagnose);
    }

    #[test]
    fn state_follows_the_events() {
        let mut state = State::default();
        state.apply(&Event::Status {
            progress: 40,
            can_back: true,
            can_forward: false,
            uri: "https://example.com/".to_owned(),
        });
        assert_eq!(state.progress, 40);
        assert!(state.can_back);
        assert_eq!(state.uri, "https://example.com/");

        state.apply(&Event::Keyboard { show: true, purpose: 1 });
        assert!(state.keyboard);
        assert_eq!(state.keyboard_purpose, 1);

        let download = Download {
            id: 7,
            stage: DownloadStage::Started,
            percent: 0,
            total_kib: 100,
            got_kib: 0,
            name: "a.bin".to_owned(),
        };
        state.apply(&Event::Download(download.clone()));
        assert_eq!(state.downloads.len(), 1);
        state.apply(&Event::Download(Download { percent: 50, stage: DownloadStage::Progress, ..download }));
        assert_eq!(state.downloads.len(), 1, "the same download, not a second one");
        assert_eq!(state.downloads[0].percent, 50);
    }

    #[test]
    fn events_are_comparable_for_a_ui() {
        assert_eq!(Event::Frame { sequence: 1 }, Event::Frame { sequence: 1 });
        assert_ne!(Event::Closed { reason: None }, Event::Closed { reason: Some("x".to_owned()) });
        assert_eq!(Event::Cleared(Ok(())), Event::Cleared(Ok(())));
    }
}
