//! The browser the desktop opens to read the web: its address bar, and the
//! text of the page at it. It does not render what the web pages send back
//! as they send it — it strips the page to the words on it and reads them,
//! links after the text. Scripts, style sheets and images it does not take.

use super::*;
use crate::canvas::Canvas;
use std::collections::VecDeque;

/// The address of the browser's own start page, made on the phone rather
/// than read from a server.
pub const HOME: &str = "skyward://home";
/// The smallest and largest the page is drawn at.
const ZOOM_MIN: f32 = 0.7;
const ZOOM_MAX: f32 = 2.2;

/// A part of a page, as its page shows it: the text as words, and the
/// images as the pictures themselves, in the order the page writes them.
#[derive(Clone)]
pub enum Block {
    Text(String),
    Image(Canvas),
}

/// How the browser stands as the page shows it.
#[derive(Clone)]
pub struct Browser {
    /// The address the bar shows, as it is typed.
    pub address: String,
    /// The page at it, as the runtime last read it, or why it could not.
    pub page: Option<Result<Page, String>>,
    /// How the page the address names stands when the runtime is looking
    /// for it; nothing until one has been asked for.
    pub loading: bool,
    /// The addresses visited, oldest first, including the one shown.
    history: VecDeque<String>,
    /// Where in `history` the address shown lies.
    at: usize,
    /// How large the page's words and pictures are drawn.
    pub zoom: f32,
}

impl Default for Browser {
    fn default() -> Self {
        Self { address: String::new(), page: None, loading: false, history: VecDeque::new(), at: 0, zoom: 1.0 }
    }
}

impl std::fmt::Debug for Browser {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Browser").field("address", &self.address).field("page", &self.page.as_ref().map(|p| p.as_ref().map(|page| (page.title.as_str(), page.blocks.len(), page.links.len())))).field("loading", &self.loading).finish()
    }
}

impl PartialEq for Browser {
    fn eq(&self, other: &Self) -> bool {
        self.address == other.address
            && self.loading == other.loading
            && self.page.is_some() == other.page.is_some()
            && match (self.page.as_ref(), other.page.as_ref()) {
                (Some(a), Some(b)) => match (a, b) {
                    (Ok(a), Ok(b)) => a.title == b.title && a.links == b.links,
                    (Err(a), Err(b)) => a == b,
                    _ => false,
                },
                (None, None) => true,
                _ => false,
            }
    }
}

/// A page the runtime read and stripped for the recovery's sake.
#[derive(Clone, Default)]
pub struct Page {
    /// The page's own title, as it writes it.
    pub title: String,
    /// The words and pictures of the page in the order it writes them.
    pub blocks: Vec<Block>,
    /// The addresses it names of links inside it, with the words the link
    /// shows, as the page wrote them, in page order. Tapping one asks for
    /// that address instead.
    pub links: Vec<(String, String)>,
}

impl Browser {
    /// Whether an earlier address can be gone back to.
    pub fn can_go_back(&self) -> bool {
        self.at > 0
    }

    /// Whether a later address can be gone forward to.
    pub fn can_go_forward(&self) -> bool {
        self.at + 1 < self.history.len()
    }
}

impl App {
    /// How the runtime last read the page at the address the bar shows, as
    /// its page shows it.
    pub fn browser_loaded(&mut self, result: Result<Page, String>, now: u64) {
        self.state.browser.page = Some(result);
        self.state.browser.loading = false;
        self.dirty = true;
        self.wake(now);
    }

    /// Say the runtime is looking for what the address names, as the page
    /// shows.
    pub(super) fn browser_loading(&mut self, now: u64) {
        self.state.browser.loading = true;
        self.state.browser.page = None;
        self.dirty = true;
        self.wake(now);
    }

    /// Whether an earlier address can be gone back to.
    pub fn can_go_back(&self) -> bool {
        self.state.browser.at > 0
    }

    /// Whether a later address can be gone forward to.
    pub fn can_go_forward(&self) -> bool {
        self.state.browser.at + 1 < self.state.browser.history.len()
    }

    /// Read what `url` names, without changing the history.
    fn browser_load(&mut self, url: String, now: u64) -> Vec<Effect> {
        if url == HOME {
            return self.browser_home_page(now);
        }
        self.state.browser.address = url.clone();
        self.browser_loading(now);
        vec![Effect::Browse { url }]
    }

    /// Remember `url` as the page now shown, then read it.
    pub(super) fn browser_go_to(&mut self, url: String, now: u64) -> Vec<Effect> {
        let b = &mut self.state.browser;
        if b.history.get(b.at) != Some(&url) {
            b.history.truncate(b.at + 1);
            b.history.push_back(url.clone());
            b.at = b.history.len() - 1;
        }
        self.browser_load(url, now)
    }

    /// The start page, written here rather than fetched from a server.
    fn browser_home_page(&mut self, now: u64) -> Vec<Effect> {
        let l = self.state.lang;
        let page = Page {
            title: "Skyward".into(),
            blocks: vec![Block::Text(
                l.pick(tri(
                    "这是恢复环境的简易浏览器。输入网址后按「前往」，页面里的链接会列在正文之后。\n\n页面不运行脚本，也不显示样式；图片会按原比例缩放后显示。",
                    "這是還原環境的簡易瀏覽器。輸入網址後按「前往」，頁面裡的連結會列在正文之後。\n\n頁面不執行指令碼，也不顯示樣式；圖片會依原比例縮放後顯示。",
                    "This is the recovery's simple browser. Type an address and press Go; the links in a page are listed after its words.\n\nPages run no scripts and show no styles; pictures are scaled to fit.",
                ))
                .to_string(),
            )],
            links: vec![(l.pick(tri("Skyward 项目", "Skyward 專案", "Skyward project")).to_string(), "https://github.com/kirklin/skyward".into())],
        };
        let b = &mut self.state.browser;
        b.address = HOME.into();
        b.page = Some(Ok(page));
        b.loading = false;
        self.dirty = true;
        self.wake(now);
        Vec::new()
    }

    /// Open the browser's start page, as chosen in its settings.
    pub(super) fn browser_home(&mut self, now: u64) -> Vec<Effect> {
        let home = self.home_url();
        let b = &mut self.state.browser;
        if b.history.get(b.at) != Some(&home) {
            b.history.truncate(b.at + 1);
            b.history.push_back(home.clone());
            b.at = b.history.len() - 1;
        }
        self.browser_load(home, now)
    }

    /// Go to the address before this one.
    pub(super) fn browser_back(&mut self, now: u64) -> Vec<Effect> {
        if !self.state.browser.can_go_back() {
            return Vec::new();
        }
        let b = &mut self.state.browser;
        b.at -= 1;
        let url = b.history[b.at].clone();
        self.browser_load(url, now)
    }

    /// Go to the address after this one.
    pub(super) fn browser_forward(&mut self, now: u64) -> Vec<Effect> {
        if !self.state.browser.can_go_forward() {
            return Vec::new();
        }
        let b = &mut self.state.browser;
        b.at += 1;
        let url = b.history[b.at].clone();
        self.browser_load(url, now)
    }

    /// Read the address shown again.
    pub(super) fn browser_refresh(&mut self, now: u64) -> Vec<Effect> {
        let url = self.state.browser.address.clone();
        if url.is_empty() {
            return Vec::new();
        }
        self.browser_load(url, now)
    }

    /// Change how large the page is drawn.
    pub(super) fn browser_zoom(&mut self, by: f32) {
        self.state.browser.zoom = (self.state.browser.zoom + by).clamp(ZOOM_MIN, ZOOM_MAX);
        self.dirty = true;
    }

    /// Change the size new pages open at, and the one shown now.
    pub(super) fn browser_default_zoom(&mut self, by: f32) {
        let zoom = (self.state.browser_default_zoom + by).clamp(ZOOM_MIN, ZOOM_MAX);
        self.state.browser_default_zoom = zoom;
        self.state.browser.zoom = zoom;
        self.dirty = true;
    }

    /// The address Home opens: the one kept in the settings, or the built-in
    /// start page when none has been chosen.
    fn home_url(&self) -> String {
        let chosen = if self.state.browser_home.trim().is_empty() {
            HOME.into()
        } else {
            self.state.browser_home.trim().to_string()
        };
        if chosen == HOME || chosen.contains("://") {
            chosen
        } else {
            format!("https://{chosen}")
        }
    }

    /// Go to what the address the bar shows names: it tells the runtime to
    /// fetch that page and hand it back stripped, an address without a
    /// scheme taken to be https.
    pub(super) fn browser_go_action(&mut self, now: u64) -> Vec<Effect> {
        let address = self.state.browser.address.trim().to_string();
        let l = self.state.lang;
        if address.is_empty() {
            self.say(l.pick(tri("请输入网址", "請輸入網址", "Enter an address")), now);
            return Vec::new();
        }
        let full = match address.find("://") {
            Some(_) => address,
            None => format!("https://{address}"),
        };
        self.browser_go_to(full, now)
    }

    /// Follow the link at `idx` in the page shown, as its bar shows it.
    pub(super) fn link_follow(&mut self, idx: usize, now: u64) -> Vec<Effect> {
        let address = self
            .state
            .browser
            .page
            .as_ref()
            .and_then(|page| page.as_ref().ok())
            .and_then(|page| page.links.get(idx))
            .map(|link| link.1.clone());
        match address {
            Some(url) => self.browser_go_to(url, now),
            None => Vec::new(),
        }
    }
}
