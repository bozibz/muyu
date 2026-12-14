//! The browser the desktop opens to read the web: the runtime
//! asks for the page at the address, then gives the screen the words of
//! it, the page's own title, and the links inside it in page order. The
//! pictures the page shows are fetched too, as a recovery can, and shown
//! where the page has them. Scripts it does not run; style sheets it reads
//! the words of.

use anyhow::{Context, Result};
use skyward_net::http::{self, Servers};
use skyward_ui::app::{Block, Page};
use skyward_ui::canvas::Canvas;
use std::io::Read;
use std::path::Path;

/// How long an address is kept for.
const LIMIT: usize = 256;
/// How many bytes of a page are read before the rest is dropped.
const MAX_BYTES: u64 = 4 * 1024 * 1024;
/// How many links the page holds, in order, before more are dropped.
const MAX_LINKS: usize = 100;
/// How many pictures of a page are shown, before the rest are not fetched.
const MAX_IMAGES: usize = 12;
/// The widest a picture is shown, in pixels.
const IMAGE_MAX_W: u32 = 800;
/// The tallest a picture is shown, in pixels, to keep it on the page.
const IMAGE_MAX_H: u32 = 900;
/// Max characters per text block; longer pages truncated at this.
const TEXT_MAX: usize = 200_000;

/// A way to ask for what is at an address, as the module holds it: the
/// worker thread `load`s it and `events` takes what it last made of it.
pub struct Worker {
    rx: std::sync::mpsc::Receiver<Result<Page, String>>,
}

impl Worker {
    pub fn start(url: String, servers: Servers) -> Result<Worker> {
        let url = if url.len() > LIMIT { url[..LIMIT].to_string() } else { url };
        let (tx, rx) = std::sync::mpsc::channel();
        std::thread::spawn(move || {
            let page = load(&url, servers);
            let _ = tx.send(page.map_err(|e| format!("{e:#}")));
        });
        Ok(Worker { rx })
    }

    /// What the worker made of the page, once it is done.
    pub fn events(&self) -> Vec<Result<Page, String>> {
        let mut out = Vec::new();
        while let Ok(result) = self.rx.try_recv() {
            out.push(result);
        }
        out
    }
}

/// Find what is at `url`: fetch the page and strip it to its words, its
/// title, its links and its pictures, in page order.
pub fn load(url: &str, servers: Servers) -> Result<Page> {
    let expanded = if url.contains("://") { url.to_string() } else { format!("https://{url}") };
    let agent = http::agent(servers.clone());
    let mut response = agent
        .get(&expanded)
        .header("User-Agent", "Mozilla/5.0 (Linux; Android 14; muyu) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Mobile Safari/537.36")
        .header("Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8")
        .header("Accept-Language", "zh-CN,zh;q=0.9,en;q=0.8")
        .call()
        .with_context(|| format!("the server answered the request for {expanded}"))?;
    let status = response.status().as_u16();
    if status != 200 && status != 201 {
        anyhow::bail!("the server answered {status}");
    }
    let content_type = response
        .headers()
        .get("Content-Type")
        .and_then(|v| v.to_str().ok())
        .map(str::to_string)
        .unwrap_or_default();
    let kind = content_type.to_ascii_lowercase();
    if ["javascript", "json", "octet-stream", "pdf", "zip", "image/"].iter().any(|s| kind.contains(s)) {
        anyhow::bail!("the site answered {} rather than a web page", content_type);
    }
    let plain = kind.contains("text/plain");

    // Read at most MAX_BYTES, whatever the page says; a page bigger
    // than that is not made for a recovery to read.
    let mut body = response.body_mut().with_config().limit(MAX_BYTES).reader();
    let mut buf = Vec::with_capacity(MAX_BYTES as usize);
    body.read_to_end(&mut buf)?;

    if plain {
        let text = String::from_utf8_lossy(&buf).into_owned();
        return Ok(Page { title: url.to_string(), blocks: vec![Block::Text(text)], links: Vec::new() });
    }

    // Some sites answer a browserless request with a whole script of their
    // own. It is not a page: do not pour its source out as the page's words.
    let head = String::from_utf8_lossy(&buf[..buf.len().min(8192)]).to_ascii_lowercase();
    if !["<!doctype", "<html", "<head", "<body", "<div", "<title"].iter().any(|s| head.contains(s)) {
        anyhow::bail!("the site answered something that is not a web page");
    }

    let raw = strip(&buf, url)?;
    Ok(fill_in_images(raw, url, &servers))
}

/// Print what the server answers for `url`, to see what the page reader
/// is given when a page does not read as it should.
pub fn diagnose(url: &str) -> Result<()> {
    let servers: skyward_net::http::Servers = Default::default();
    *servers.lock().expect("the DNS list is not held") = vec![
        std::net::Ipv4Addr::new(223, 5, 5, 5),
        std::net::Ipv4Addr::new(8, 8, 8, 8),
        std::net::Ipv4Addr::new(1, 1, 1, 1),
    ];
    let agent = http::agent(servers.clone());
    let mut response = agent
        .get(url)
        .header("User-Agent", "Mozilla/5.0 (Linux; Android 14; muyu) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Mobile Safari/537.36")
        .header("Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8")
        .header("Accept-Language", "zh-CN,zh;q=0.9,en;q=0.8")
        .call()
        .with_context(|| format!("request {url}"))?;
    println!("status {}", response.status().as_u16());
    println!("content-type {:?}", response.headers().get("Content-Type").and_then(|v| v.to_str().ok()));
    let mut buf = Vec::new();
    response.body_mut().with_config().limit(4 * 1024 * 1024).reader().read_to_end(&mut buf)?;
    println!("bytes {}", buf.len());
    println!("head {:?}", String::from_utf8_lossy(&buf[..buf.len().min(1600)]));
    // /data is not mounted in the recovery, so the page is kept where the
    // recovery's own files are.
    match std::fs::write("/tmp/skyward-page.html", &buf) {
        Ok(()) => println!("saved /tmp/skyward-page.html"),
        Err(e) => println!("not saved: {e:#}"),
    }
    // And what the browser makes of it, pictures decoded and all.
    let page = fill_in_images(strip(&buf, url)?, url, &servers);
    for block in &page.blocks {
        match block {
            Block::Text(text) => println!("TEXT {:?}", &text[..text.len().min(120)]),
            Block::Image(image) => println!("IMAGE {}x{}", image.w, image.h),
        }
    }
    println!("links {}", page.links.len());
    Ok(())
}

/// Print what the page reader would show for a page saved by `fetch`.
pub fn diagnose_strip(path: &Path) -> Result<()> {
    let buf = std::fs::read(path).with_context(|| format!("read {}", path.display()))?;
    let raw = strip(&buf, "https://www.bing.com/")?;
    for block in &raw.blocks {
        match block {
            RawBlock::Text(text) => println!("TEXT {:?}", &text[..text.len().min(400)]),
            RawBlock::Image(src, alt) => println!("IMAGE {src} {alt}"),
        }
    }
    println!("links {}", raw.links.len());
    Ok(())
}

/// Where the page at `url` is rooted: the scheme, host and port it goes
/// to.
fn origin(url: &str) -> Option<&str> {
    let scheme_end = url.find("://")? + 3;
    let host_end = url[scheme_end..].find('/').map(|i| scheme_end + i)?;
    Some(&url[..host_end])
}

/// The address an attribute of a tag carries, as the page writes it;
/// `href`, `src` and `srcset` go by different names and different shapes.
fn resolve(base: &str, href: &str) -> Option<String> {
    match (
        href.starts_with("http://") || href.starts_with("https://"),
        href.starts_with('/'),
        href.starts_with("//"),
    ) {
        (true, _, _) => Some(href.to_string()),
        (_, false, true) => Some(format!("https:{href}")),
        (_, true, false) => Some(format!("{}{}", origin(base)?, href)),
        _ => None.or_else(|| Some(resolve_rel(base, href))),
    }
}

/// Where a relative image reference resolves, from `base`.
fn resolve_rel(base: &str, path: &str) -> String {
    match origin(base) {
        Some(o) => {
            let base_path = &base[o.len()..];
            // /x where base is https://host/a/b
            let dir = match base_path.rfind('/') {
                Some(i) => &base_path[..=i],
                None => "/",
            };
            if path.starts_with('/') {
                format!("{o}{path}")
            } else {
                format!("{o}{dir}{path}")
            }
        }
        None => path.to_string(),
    }
}

/// A block as the parser writes it, with the images by their addresses
/// still to fetch.
enum RawBlock {
    Text(String),
    Image(String, String), // address, alt text
}

struct RawPage {
    title: String,
    blocks: Vec<RawBlock>,
    links: Vec<(String, String)>,
}

/// A page the browser keeps for itself, its images still to fetch.
fn strip(html: &[u8], base: &str) -> Result<RawPage> {
    let text = String::from_utf8_lossy(html);
    let mut title = String::new();
    let mut page = RawPage { title: String::new(), blocks: Vec::new(), links: Vec::new() };
    let mut out = String::with_capacity(text.len() / 2);

    let mut skip: Option<&'static str> = None;   // Inside <script>, <style> or <noscript>.
    let mut in_title = false;                    // Between <title> and </title>.
    let mut in_anchor = false;                   // Between <a href=...> and </a>.
    let mut anchor_url = String::new();
    let mut anchor_text = String::new();
    let mut at_tag;
    let mut token = String::new();               // Whitespace-collapsed text pending flush.
    let mut fresh = true;

    let flush_word = |fresh: &mut bool, token: &mut String, out: &mut String| {
        if token.is_empty() { return; }
        if !*fresh { out.push(' '); }
        out.push_str(token);
        *fresh = false;
        token.clear();
    };
    // End the text block, once it says anything, and start a new one at
    // the next word.
    let flush_block = |fresh: &mut bool, token: &mut String, out: &mut String, blocks: &mut Vec<RawBlock>| {
        flush_word(fresh, token, out);
        if !out.trim().is_empty() {
            blocks.push(RawBlock::Text(std::mem::take(out)));
        } else {
            out.clear();
        }
        *fresh = true;
    };

    let bytes = text.as_bytes();
    let mut i = 0;
    while i < bytes.len() {
        // Index by bytes, but read whole characters: a page in Chinese
        // keeps its words by their UTF-8 characters, not their bytes.
        let ch = text[i..].chars().next().expect("the index stays on a character boundary");
        let step = ch.len_utf8();
        // Inside a script, style, noscript, iframe or svg only a tag matters:
        // it may be the one that ends the block. Every other character is
        // for the machine, not a word for the page.
        if skip.is_some() && ch != '<' {
            i += step;
            continue;
        }
        if ch == '<' {
            // End the text before a tag, once it says anything.
            flush_word(&mut fresh, &mut token, &mut out);
            let mut j = i + 1;
            if j < bytes.len() && bytes[j] == b'!' || j < bytes.len() && bytes[j] == b'?' {
                // Comment or declaration.
                while j < bytes.len() && bytes[j] != b'>' { j += 1; }
                i = j.saturating_add(1);
                continue;
            }
            while j < bytes.len() && bytes[j] != b'>' { j += 1; }
            let tag = &text[i..j.min(text.len())];
            at_tag = Some(tag.to_string());
            i = j.saturating_add(1);

            let Some(tag) = at_tag else { continue };
            let tag = tag.trim();

            // Close or switch skipping. The tag holds its opening `<`; take
            // that off before the slash and the name.
            let body = tag.trim().trim_start_matches('<');
            let closing = body.starts_with('/');
            let name = body
                .trim_start_matches('/')
                .split([' ', '\t', '\r', '\n'])
                .next()
                .unwrap_or("")
                .to_ascii_lowercase();

            if skip.is_some() {
                if closing && name == skip.unwrap() {
                    skip = None;
                }
                // Whatever the tag inside a script/style/noscript block is,
                // it is for the machine, not for us; it says nothing.
                continue;
            }
            match name.as_str() {
                "script" | "style" | "noscript" | "iframe" | "svg" => { skip = Some(match name.as_str() {
                    "script" => "script",
                    "style" => "style",
                    "noscript" => "noscript",
                    "iframe" => "iframe",
                    "svg" => "svg",
                    _ => unreachable!(),
                }); continue; }
                _ => {}
            }

            match (closing, name.as_str()) {
                (false, "title") => { in_title = true; continue; }
                (true, "title") => { in_title = false; continue; }
                (true, "a") => {
                    if in_anchor && !anchor_url.is_empty() && page.links.len() < MAX_LINKS {
                        let label = anchor_text.trim().to_string();
                        page.links.push((label, anchor_url.clone()));
                    }
                    in_anchor = false;
                    anchor_url.clear();
                    anchor_text.clear();
                    continue;
                }
                (false, "a") => {
                    in_anchor = true;
                    anchor_text.clear();
                    let href = tag
                        .split([' ', '\t', '\r', '\n'])
                        .find_map(|part| part.strip_prefix("href=\"").or_else(|| part.strip_prefix("href='")).map(str::to_string))
                        .and_then(|rest| rest.split(['"', '\'', '>']).next().map(str::to_string))
                        .map(|s| s.replace("&amp;", "&"))
                        .unwrap_or_default();
                    let full = match (href.starts_with("http://") || href.starts_with("https://"), href.starts_with('/')) {
                        (true, _) => href,
                        (false, true) => origin(base).map(|o| format!("{o}{href}")).unwrap_or_default(),
                        _ => String::new(),
                    };
                    anchor_url = full;
                    continue;
                }
                // Pictures: pick up the address they want to show.
                (false, "img") => {
                    let src = tag
                        .split([' ', '\t', '\r', '\n'])
                        .find_map(|part| part.strip_prefix("src=\"").or_else(|| part.strip_prefix("src='")).map(str::to_string))
                        .and_then(|rest| rest.split(['"', '\'', '>']).next().map(str::to_string))
                        .map(|s| s.replace("&amp;", "&"))
                        .unwrap_or_default();
                    let alt = tag
                        .split([' ', '\t', '\r', '\n'])
                        .find_map(|part| part.strip_prefix("alt=\"").or_else(|| part.strip_prefix("alt='")).map(str::to_string))
                        .and_then(|rest| rest.split(['"', '\'', '>']).next().map(str::to_string))
                        .unwrap_or_else(|| "图片".to_string());
                    let src = resolve(base, &src).unwrap_or_default();
                    if !src.is_empty() && page.blocks.iter().filter(|b| matches!(b, RawBlock::Image(..))).count() < MAX_IMAGES {
                        flush_block(&mut fresh, &mut token, &mut out, &mut page.blocks);
                        page.blocks.push(RawBlock::Image(src, alt));
                    }
                    let _ = in_anchor; // images inside anchors are left where they are; the link is just the words.
                    continue;
                }
                // Line-breaking block elements: start a new line.
                (false, "p") | (false, "br") | (false, "li") | (false, "tr") | (false, "td") | (false, "th")
                | (false, "h1") | (false, "h2") | (false, "h3") | (false, "h4") | (false, "h5") | (false, "h6")
                | (false, "article") | (false, "section") | (false, "div") | (false, "pre") | (false, "ul") | (false, "ol") => {
                    if !out.is_empty() && !out.ends_with('\n') {
                        out.push('\n');
                        fresh = true;
                    }
                    continue;
                }
                (true, "p") | (true, "h1") | (true, "h2") | (true, "h3") | (true, "h4") | (true, "h5") | (true, "h6")
                | (true, "article") | (true, "section") | (true, "ul") | (true, "ol") | (true, "li") => {
                    if !out.is_empty() && !out.ends_with('\n') {
                        out.push('\n');
                        fresh = true;
                    }
                    continue;
                }
                _ => {}
            }
            continue;
        } else if ch == '&' && i + 1 < bytes.len() {
            // An entity: decode it to what it is.
            let mut j = i;
            let mut entity = String::new();
            while j < bytes.len() && bytes[j] != b';' && j - i < 10 {
                entity.push(bytes[j] as char);
                j += 1;
            }
            if j < bytes.len() && bytes[j] == b';' {
                let decode = match entity.to_ascii_lowercase().as_str() {
                    "amp" => Some('&'),
                    "lt" => Some('<'),
                    "gt" => Some('>'),
                    "quot" => Some('"'),
                    "apos" | "#39" => Some('\''),
                    "nbsp" => Some(' '),
                    "mdash" | "#8212" => Some('—'),
                    "ndash" | "#8211" => Some('–'),
                    "middot" => Some('·'),
                    "copy" => Some('©'),
                    "hellip" => Some('…'),
                    "lsquo" | "#8216" => Some('\''),
                    "rsquo" | "#8217" => Some('\''),
                    "ldquo" | "#8220" => Some('"'),
                    "rdquo" | "#8221" => Some('"'),
                    _ => entity
                        .strip_prefix('#')
                        .and_then(|n| n.parse::<u32>().ok())
                        .and_then(char::from_u32),
                };
                match decode {
                    Some(ch) => {
                        if in_title { title.push(ch); } else if in_anchor { anchor_text.push(ch); }
                        else if out.len() < TEXT_MAX {
                            if ch == ' ' { token.push(' '); } else { token.push(ch); }
                        }
                        i = j + 1;
                        continue;
                    }
                    None => { token.push('&'); token.push_str(&entity); i = j + 1; continue; }
                }
            } else {
                token.push('&');
                i += step;
                continue;
            }
        } else if ch.is_ascii_whitespace() || token.len() < TEXT_MAX {
            // A character of the text.
            if ch.is_ascii_whitespace() && token.is_empty() && fresh {
                // Leading space on a new line; skip it.
            } else if ch.is_ascii_whitespace() {
                token.push(' ');
            } else if in_title {
                title.push(ch);
            } else if in_anchor {
                anchor_text.push(ch);
            } else {
                token.push(ch);
            }
        } else {
            // The page has run out of room.
            break;
        }
        i += step;
    }
    flush_block(&mut fresh, &mut token, &mut out, &mut page.blocks);

    // Combine all the text-only blocks into one path if the parser had to
    // split for images. Lose the trailing paragraph newline so the renderer
    // owns the line endings.
    if page.blocks.is_empty() && !out.trim().is_empty() {
        page.blocks.push(RawBlock::Text(std::mem::take(&mut out)));
    }

    page.title = title.trim().to_string();
    if page.title.is_empty() { page.title = base.to_string(); }
    Ok(page)
}

/// Take what the parser made of the page and fetch the pictures it names,
/// now deciding whether they are too big or corrupt to show.
fn fill_in_images(raw: RawPage, _base: &str, servers: &Servers) -> Page {
    use std::io::Read;

    let agent = http::agent(servers.clone());
    // Choose ahead so we only make the HTTP requests where we intend to use
    // what came back.
    let mut blocks: Vec<Block> = Vec::with_capacity(raw.blocks.len());
    for block in raw.blocks {
        match block {
            RawBlock::Text(text) => blocks.push(Block::Text(text)),
            RawBlock::Image(url, alt) => {
                let _ = alt; // An alt text is a page the browser cannot show anyway.
                let fetch = || -> Result<Canvas> {
                    let response = agent.get(&url).call().with_context(|| format!("the picture at {url}"))?;
                    let status = response.status().as_u16();
                    if status != 200 {
                        anyhow::bail!("the picture at {url} answered {status}");
                    }
                    let bytes = response.into_body().into_reader();
                    let mut buf = Vec::with_capacity(64 * 1024);
                    bytes.take(6 * 1024 * 1024).read_to_end(&mut buf)?;
                    let canvas = Canvas::from_reader(&buf)?;
                    fit_image(canvas)
                };
                match fetch() {
                    Ok(canvas) => blocks.push(Block::Image(canvas)),
                    Err(e) => {
                        let said = format!("（图片无法显示：{e:#}）");
                        blocks.push(Block::Text(said));
                    }
                }
            }
        }
    }
    Page { title: raw.title, blocks, links: raw.links }
}

/// Shrink a decoded picture to what the screen can hold, keeping its
/// proportions, never bigger than [`IMAGE_MAX_W`] by [`IMAGE_MAX_H`].
fn fit_image(img: Canvas) -> Result<Canvas> {
    let (w, h) = (img.w, img.h);
    if img.w == 0 || img.h == 0 {
        anyhow::bail!("the picture is empty");
    }
    let scale = ((IMAGE_MAX_W as f32) / w as f32).min((IMAGE_MAX_H as f32) / h as f32).min(1.0);
    let (nw, nh) = ((w as f32 * scale).round() as u32, (h as f32 * scale).round() as u32);
    if (nw, nh) == (w, h) {
        return Ok(img);
    }
    let mut out = Canvas::new(nw, nh);
    out.blit_scaled(&img, nw as f32, nh as f32);
    Ok(out)
}
