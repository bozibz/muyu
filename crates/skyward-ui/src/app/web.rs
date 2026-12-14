//! The browser page: the address it is on, what the engine draws there, and
//! how far the engine has come to drawing it.
//!
//! The engine itself runs in the runtime (`crates/skyward/src/browser.rs`)
//! and the page keeps only what it shows. [`WebTold`] is the one door the
//! runtime tells the page through, and [`WebOut`] the one it is asked
//! through, so the page can be worked in a test without a phone, a runtime
//! package or a GPU.

use super::*;

/// The page the browser starts on when nothing else has been asked for.
/// It is fuxi's default, the browser the engine's first build was made for.
pub const HOME: &str = "https://www.bing.com";

/// The engine's frame: this many pixels across and down, `B, G, R, A` a
/// pixel, as the engine writes it. The logical page is 360 by 700, a third
/// of each, so the frame is drawn shrunk into the room the page has.
pub const FRAME_WIDTH: u32 = 1080;
pub const FRAME_HEIGHT: u32 = 2100;
/// The engine's logical view: the page's own points, which touches are sent
/// in and which its frame is a third of.
pub const PAGE_WIDTH: i16 = 360;
pub const PAGE_HEIGHT: i16 = 700;
/// The one finger the page sends: the engine's touch ids are its own, and
/// a single finger is enough for a recovery.
pub const WEB_TOUCH: u8 = 0;

/// How far the browser has come: the runtime package on the phone, the
/// engine running from it, or what stopped either.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub enum WebStanding {
    /// Nobody has asked for the browser yet.
    #[default]
    Idle,
    /// The runtime package is on its way: `done` of `total` bytes, when the
    /// size is known.
    Fetching { done: u64, total: Option<u64> },
    /// The runtime package is whole, and is being unpacked and checked
    /// against the digest this build was made for.
    Unpacking,
    /// The runtime is in place and the engine is being started from it.
    Prepared,
    /// The engine is running, and the page it shows has come this far.
    Running { progress: u8 },
    /// The engine ran and was closed, or stopped by itself. The page shows
    /// why, when it said.
    Stopped(String),
    /// The runtime could not be fetched and unpacked, or the engine could
    /// not be started.
    Failed(String),
}

impl WebStanding {
    /// Whether the runtime is being fetched or unpacked.
    pub fn fetching(&self) -> bool {
        matches!(self, WebStanding::Fetching { .. } | WebStanding::Unpacking)
    }
}

/// Where the keys write while the browser's keyboard is up: nowhere, the
/// address bar, or the field the page put its own keys up for.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum WebFocus {
    #[default]
    None,
    Address,
    Page,
}

/// The browser's share of the page's state.
#[derive(Clone, Debug, PartialEq)]
pub struct Web {
    /// What the address bar holds, and what the next load asks for.
    pub url: String,
    /// The address the engine last reported, which the bar shows unless the
    /// user is typing on it.
    pub uri: String,
    /// How far the browser has come.
    pub stage: WebStanding,
    /// Whether the keys are up for the address bar.
    pub keyboard: bool,
    /// Why the keys are up: the engine's keyboard purpose, which a future
    /// build may use to draw a numeric or a password keyboard.
    pub purpose: u8,
    pub can_back: bool,
    pub can_forward: bool,
    /// What the engine last refused, shown beside the page.
    pub error: Option<String>,
    /// Whether the compact bar is over the page: it slides away when the
    /// page is touched, as the browser the engine was built for does.
    pub bar: bool,
    /// The engine's downloads, newest last: the browser this page copies
    /// lists them over the page, and what is still coming can be called off.
    pub downloads: Vec<WebDownload>,
    /// Where the keys write while they are up.
    pub focus: WebFocus,
    /// The address bar still holds the address it was given, so the first
    /// key typed takes it away rather than adding to it.
    pub fresh: bool,
    /// The list of the engine's downloads is open over the page.
    pub downloads_open: bool,
    /// The Chinese input reads pinyin, rather than the Latin letters.
    pub ime: bool,
    /// The pinyin read so far, whose characters are offered above the keys.
    pub ime_text: String,
}

/// One of the engine's downloads, as the page lists it.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WebDownload {
    pub id: u32,
    pub name: String,
    /// How far it has come, 0 to 100.
    pub percent: u8,
    pub total_kib: u64,
    pub got_kib: u64,
    /// Still coming, so that it can be called off.
    pub running: bool,
}

impl Default for Web {
    fn default() -> Self {
        Web {
            url: HOME.to_string(),
            uri: HOME.to_string(),
            stage: WebStanding::Idle,
            keyboard: false,
            purpose: 0,
            can_back: false,
            can_forward: false,
            error: None,
            bar: true,
            downloads: Vec::new(),
            focus: WebFocus::None,
            fresh: false,
            downloads_open: false,
            ime: false,
            ime_text: String::new(),
        }
    }
}

/// One frame of the engine's screen, as it came in: `B, G, R, A` a pixel,
/// `FRAME_WIDTH` by `FRAME_HEIGHT` of them.
#[derive(Clone, Debug, PartialEq)]
pub struct WebFrame {
    /// Which frame it is, in the engine's count: a frame already drawn is
    /// never drawn again.
    pub sequence: u32,
    pub pixels: Vec<u8>,
}

/// Where the engine's frame stands on the page, and which part of it shows:
/// the picture is enlarged to cover `rect` with its proportions kept, and
/// what runs past an edge is cut off. A touch on `rect` is a touch on the
/// engine's page at the point `scale` puts it, from the frame's row
/// `src_y` on.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct WebView {
    /// The part of the screen the picture covers.
    pub rect: Rect,
    /// The frame's first row shown, in its own pixels.
    pub src_y: f32,
    /// How many screen pixels one frame pixel takes.
    pub scale: f32,
}

/// What the runtime tells the page about the browser.
#[derive(Clone, Debug, PartialEq)]
pub enum WebTold {
    /// How far the runtime, and then the engine, has come.
    Stage(WebStanding),
    /// A new frame to draw.
    Frame(WebFrame),
    /// Where the page is and whether it can go back or forward.
    Status { progress: u8, can_back: bool, can_forward: bool, uri: String },
    /// The engine failed at something, in its own words.
    Error(String),
    /// The engine wants the keys shown, or taken away.
    Keyboard { show: bool, purpose: u8 },
    /// The engine ended, with the reason it gave if it gave one.
    Closed(Option<String>),
}

/// What the page asks the runtime to tell the engine. It is the page's own
/// name for the engine's outbound messages, so the UI crate needs no
/// dependency on the browser crate.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum WebOut {
    /// Load `url`, a full address.
    Open(String),
    Back,
    Forward,
    Reload,
    Stop,
    /// A finger went down on the engine's picture, at `x`, `y` of its 360
    /// by 700 logical page.
    TouchDown { x: i16, y: i16, id: u8 },
    /// The finger moved there.
    TouchMove { x: i16, y: i16, id: u8 },
    /// The finger came up there.
    TouchUp { x: i16, y: i16, id: u8 },
    /// Call off the download of this id.
    CancelDownload(u32),
    /// A key of the screen's own keyboard, to the field the page put its
    /// keys up for: a letter, or what `\\r`, `\\x08` and the space are.
    Key(char),
    /// Close the engine, and let the runtime keep what it was showing.
    Close,
}

impl App {
    /// What the runtime told the page.
    pub fn web_told(&mut self, told: WebTold) {
        match told {
            WebTold::Stage(stage) => self.web_stage(stage),
            WebTold::Frame(frame) => self.web_frame(frame),
            WebTold::Status { progress, can_back, can_forward, uri } => {
                self.web_status(progress, can_back, can_forward, uri)
            }
            WebTold::Error(why) => self.web_error(why),
            WebTold::Keyboard { show, purpose } => self.web_keyboard(show, purpose),
            WebTold::Closed(reason) => self.web_closed(reason),
        }
    }

    /// How far the runtime, and then the engine, has come.
    pub fn web_stage(&mut self, stage: WebStanding) {
        self.state.web.stage = stage;
        self.refresh();
    }

    /// The runtime is in place: the engine is being started from it.
    pub fn web_preparing(&mut self) {
        self.state.web.stage = WebStanding::Prepared;
        self.refresh();
    }

    /// The engine is running, with nothing loaded yet.
    pub fn web_ready(&mut self) {
        self.state.web.stage = WebStanding::Running { progress: 0 };
        self.state.web.error = None;
        self.refresh();
    }

    /// The engine's news of one of its downloads: listed while it is there,
    /// updated as it comes, and kept when it ends.
    pub fn web_download(&mut self, id: u32, name: String, percent: u8, total_kib: u64, got_kib: u64, running: bool) {
        let entry = WebDownload { id, name, percent, total_kib, got_kib, running };
        match self.state.web.downloads.iter_mut().find(|download| download.id == id) {
            Some(shown) => *shown = entry,
            None => self.state.web.downloads.push(entry),
        }
        while self.state.web.downloads.len() > 4 {
            self.state.web.downloads.remove(0);
        }
        self.refresh();
    }

    /// Where the engine's page is, and whether it can go back or forward.
    pub fn web_status(&mut self, progress: u8, can_back: bool, can_forward: bool, uri: String) {
        self.state.web.stage = WebStanding::Running { progress };
        self.state.web.can_back = can_back;
        self.state.web.can_forward = can_forward;
        self.state.web.uri = uri.clone();
        // The bar follows the engine, except while a finger is on it: what
        // is typed there is the next address, not this one.
        if self.state.web.focus != WebFocus::Address {
            self.state.web.url = uri;
            self.state.web.fresh = false;
        }
        self.refresh();
    }

    /// The engine failed at something, in its own words. The page keeps
    /// running: the next load may well work.
    pub fn web_error(&mut self, why: String) {
        self.state.web.error = Some(why);
        self.refresh();
    }

    /// The page put its own keys up, or took them away: the screen's keys
    /// follow, and what they write goes to the page rather than the bar.
    pub fn web_keyboard(&mut self, show: bool, purpose: u8) {
        if show {
            self.state.web.focus = WebFocus::Page;
            self.state.web.keyboard = true;
            self.state.web.purpose = purpose;
            // The bar carries the address being typed on, so it stays up
            // while the keys are.
            self.state.web.bar = true;
        } else if self.state.web.focus == WebFocus::Page {
            self.state.web.focus = WebFocus::None;
            self.state.web.keyboard = false;
            self.state.web.ime_text.clear();
        }
        self.refresh();
    }

    /// The keys' own button took them away, whichever field asked for them.
    pub fn web_keys_off(&mut self) {
        if self.state.web.keyboard {
            self.state.web.keyboard = false;
            self.state.web.focus = WebFocus::None;
            self.state.web.ime_text.clear();
            self.refresh();
        }
    }

    /// The address bar was touched: the keys come up for it, and the
    /// address it holds is taken away by the first key typed.
    pub fn web_address(&mut self) {
        self.state.web.focus = WebFocus::Address;
        self.state.web.keyboard = true;
        self.state.web.fresh = true;
        self.state.web.bar = true;
        self.state.layer = Layer::Letters;
        self.refresh();
    }

    /// The keys wrote `ch` into the page's own field.
    pub fn web_page_key(&mut self, ch: char) -> Vec<Effect> {
        vec![Effect::WebSend(WebOut::Key(ch))]
    }

    /// The characters the pinyin read so far can stand for, likeliest
    /// first: empty until the keys have read some.
    pub fn ime_candidates(&self) -> &'static str {
        crate::pinyin::lookup(&self.state.web.ime_text)
    }

    /// Show or hide the compact bar over the page.
    pub fn web_bar(&mut self, show: bool) {
        if self.state.web.bar != show {
            self.state.web.bar = show;
            self.refresh();
        }
    }

    /// The engine ended, with the reason it gave if it gave one.
    pub fn web_closed(&mut self, reason: Option<String>) {
        self.state.web.stage = WebStanding::Stopped(reason.unwrap_or_default());
        self.state.web.keyboard = false;
        self.web_frame = None;
        // The fingers the page held are gone with it.
        self.web_fingers = [None; 2];
        self.refresh();
    }

    /// The runtime could not be fetched and unpacked, or the engine could
    /// not be started: the page says why, and offers to try again.
    pub fn web_failed(&mut self, why: String) {
        self.state.web.stage = WebStanding::Failed(why);
        self.state.web.keyboard = false;
        self.web_frame = None;
        self.web_fingers = [None; 2];
        self.refresh();
    }

    /// One frame of the engine's screen, to draw when the page next does.
    /// A frame of the engine's screen, copied into the buffer the page
    /// keeps, so a frame does not make and drop a buffer of its own every
    /// time the engine draws one.
    pub fn web_frame_copied(&mut self, sequence: u32, pixels: &[u8]) {
        let want = (FRAME_WIDTH * FRAME_HEIGHT * 4) as usize;
        if pixels.len() != want {
            self.state.web.error = Some(format!("the engine sent a frame of {} bytes, not {want}", pixels.len()));
            self.refresh();
            return;
        }
        match &mut self.web_frame {
            Some(frame) if frame.pixels.len() == want => {
                frame.sequence = sequence;
                frame.pixels.copy_from_slice(pixels);
            }
            _ => self.web_frame = Some(WebFrame { sequence, pixels: pixels.to_vec() }),
        }
        // The page draws the engine's picture into its own canvas, so a
        // frame is not on the panel until the page is drawn again.
        self.refresh();
    }

    pub fn web_frame(&mut self, frame: WebFrame) {
        let want = (FRAME_WIDTH * FRAME_HEIGHT * 4) as usize;
        if frame.pixels.len() != want {
            self.state.web.error = Some(format!(
                "the engine sent a frame of {} bytes, not {want}",
                frame.pixels.len()
            ));
            self.refresh();
            return;
        }
        self.web_frame = Some(frame);
        self.refresh();
    }

    /// Load what is typed in the address bar. The address is taken as typed
    /// when it names a scheme, and as `https://` otherwise, the way the
    /// download page takes one.
    pub(super) fn web_go(&mut self, now: u64) -> Vec<Effect> {
        let l = self.state.lang;
        let mut url = self.state.web.url.trim().to_string();
        if url.is_empty() {
            self.say(l.pick(tri("请输入网址", "請輸入網址", "Enter an address")), now);
            return Vec::new();
        }
        if !url.contains("://") {
            url = format!("https://{url}");
        }
        if !(url.starts_with("http://") || url.starts_with("https://")) {
            self.say(
                l.pick(tri("只能打开 http 或 https 网址", "只能開啟 http 或 https 網址", "Only http or https addresses open")),
                now,
            );
            return Vec::new();
        }
        self.open_web_address(url)
    }

    /// Ask the engine for `url`, and show it in the bar from here on. The
    /// runtime is brought up too when no engine is running: a page that
    /// failed to start, or was closed, opens the address typed into it.
    fn open_web_address(&mut self, url: String) -> Vec<Effect> {
        let restart = !matches!(
            self.state.web.stage,
            WebStanding::Running { .. }
                | WebStanding::Fetching { .. }
                | WebStanding::Unpacking
                | WebStanding::Prepared
        );
        self.state.web.url = url.clone();
        self.state.web.uri = url.clone();
        self.state.web.keyboard = false;
        self.state.web.focus = WebFocus::None;
        self.state.web.fresh = false;
        self.state.web.ime_text.clear();
        self.state.web.error = None;
        if restart && self.state.web.stage == WebStanding::Idle {
            self.state.web.stage = WebStanding::Prepared;
        }
        self.refresh();
        let mut fx = vec![Effect::WebSend(WebOut::Open(url.clone()))];
        if restart {
            fx.push(Effect::WebStart { url });
        }
        fx
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::app::testing::*;

    #[test]
    fn a_browser_starts_on_the_home_page_and_the_engine_keeps_it_in_step() {
        let mut app = App::new(Screen::Web, W, H, PPD);
        assert_eq!(app.state.web.url, HOME);
        assert_eq!(app.state.web.stage, WebStanding::Idle);

        app.web_told(WebTold::Status {
            progress: 30,
            can_back: true,
            can_forward: false,
            uri: "https://example.com/a".into(),
        });
        assert_eq!(app.state.web.stage, WebStanding::Running { progress: 30 });
        assert!(app.state.web.can_back);
        assert_eq!(app.state.web.uri, "https://example.com/a");
        assert_eq!(app.state.web.url, "https://example.com/a", "the bar follows the engine");

        // While the keys are up the bar holds what is being typed, and the
        // engine's next answer does not take it away.
        app.state.web.keyboard = true;
        app.web_told(WebTold::Status {
            progress: 100,
            can_back: true,
            can_forward: true,
            uri: "https://example.com/b".into(),
        });
        assert_eq!(app.state.web.url, "https://example.com/a");
        assert_eq!(app.state.web.uri, "https://example.com/b");
        assert!(app.state.web.can_forward);
    }

    #[test]
    fn a_failed_runtime_and_a_closed_engine_are_both_said_on_the_page() {
        let mut app = App::new(Screen::Web, W, H, PPD);
        app.web_told(WebTold::Stage(WebStanding::Failed("no route to the host".into())));
        assert!(matches!(app.state.web.stage, WebStanding::Failed(ref why) if why.contains("no route")));

        app.web_ready();
        app.web_frame(WebFrame { sequence: 1, pixels: vec![0; (FRAME_WIDTH * FRAME_HEIGHT * 4) as usize] });
        assert!(app.web_frame.is_some());
        app.web_told(WebTold::Closed(Some("the worker stopped".into())));
        assert!(matches!(app.state.web.stage, WebStanding::Stopped(ref why) if why.contains("worker")));
        assert!(app.web_frame.is_none(), "a closed engine leaves no frame behind");
        assert!(!app.state.web.keyboard);
    }

    #[test]
    fn an_address_without_a_scheme_is_taken_as_https() {
        let mut app = App::new(Screen::Web, W, H, PPD);
        // An engine already running only needs the address.
        app.state.web.stage = WebStanding::Running { progress: 100 };
        app.state.web.url = " example.com/a ".into();
        let fx = app.web_go(0);
        assert_eq!(fx, vec![Effect::WebSend(WebOut::Open("https://example.com/a".into()))]);
        assert!(!app.state.web.keyboard);
        assert_eq!(app.state.web.uri, "https://example.com/a");
    }

    #[test]
    fn an_address_typed_into_a_dead_page_brings_the_runtime_up() {
        let mut app = App::new(Screen::Web, W, H, PPD);
        app.state.web.stage = WebStanding::Failed("no route to the host".into());
        app.state.web.url = "example.com/b".into();
        let fx = app.web_go(0);
        let at = "https://example.com/b";
        assert_eq!(fx, vec![Effect::WebSend(WebOut::Open(at.into())), Effect::WebStart { url: at.into() }]);
    }
}
