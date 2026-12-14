//! The worker's wire protocol: one 2072-byte message per datagram, and the
//! address rules the worker applies before it loads anything.
//!
//! Every constant here is transcribed from the worker's own `protocol.hpp`
//! (the prebuilt `aera-browser-worker` is the reference implementation), so
//! the shapes below must not be "tidied": a field order or a limit that
//! drifts from that header makes the worker quit on the first message or,
//! worse, on the first acknowledgement.

use std::borrow::Cow;

/// `kMagic`, "ARP2". Every message carries it in both directions.
pub const MAGIC: u32 = 0x4152_5032;
/// `kWidth`: the worker's backing surface, in physical pixels.
pub const W: i32 = 1080;
/// `kHeight`.
pub const H: i32 = 2100;
/// `kViewWidth`: the logical viewport touch coordinates are in.
pub const VIEW_W: i32 = 360;
/// `kViewHeight`.
pub const VIEW_H: i32 = 700;
/// `kDeviceScale`: 1080 / 360 == 2100 / 700 == 3.
pub const SCALE: f64 = 3.0;
/// `kFrameBytes`: one ARGB8888 frame.
pub const FRAME_BYTES: u32 = W as u32 * H as u32 * 4; // 9_072_000
/// `kFrameSlots`.
pub const FRAME_SLOTS: u32 = 2;
/// `kSharedBytes`: the file behind fd 3 must be exactly this long.
pub const SHARED_BYTES: u32 = FRAME_BYTES * FRAME_SLOTS; // 18_144_000
/// `sizeof(Message)`.
pub const MESSAGE_BYTES: usize = 2072;
/// `sizeof(Message::text)`.
pub const TEXT_BYTES: usize = 2048;
/// The worker refuses an address longer than this, before normalisation.
pub const MAX_ADDRESS: usize = 2040;
/// The worker refuses a normalised address this long or longer.
pub const MAX_NORMALISED: usize = 2048;

const _: () = assert!(MESSAGE_BYTES == 24 + TEXT_BYTES);
const _: () = assert!(FRAME_BYTES == 9_072_000);
const _: () = assert!(SHARED_BYTES == 18_144_000);

/// `enum class Kind`. The numbers are the ABI; the names are for us.
#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Kind {
    // host → worker
    Open = 1,
    Back = 2,
    Forward = 3,
    Reload = 4,
    Stop = 5,
    TouchDown = 6,
    TouchMove = 7,
    TouchUp = 8,
    Key = 9,
    /// Acknowledge the frame numbered `sequence`; the worker quits if it does
    /// not match the frame it is waiting on.
    Ack = 10,
    Close = 11,
    SetZoom = 12,
    DownloadCancel = 13,
    SetCookiePolicy = 14,
    ClearBrowsingData = 15,
    // worker → host
    Frame = 32,
    Status = 33,
    Error = 34,
    KeyboardShow = 35,
    KeyboardHide = 36,
    DownloadStarted = 37,
    DownloadProgress = 38,
    DownloadFinished = 39,
    DownloadFailed = 40,
    DownloadCancelled = 41,
    BrowsingDataCleared = 42,
    BrowsingDataFailed = 43,
}

impl Kind {
    /// The `Kind` with this number, or `None` where the worker would take the
    /// `default:` arm.
    pub const fn from_code(code: u32) -> Option<Kind> {
        Some(match code {
            1 => Kind::Open,
            2 => Kind::Back,
            3 => Kind::Forward,
            4 => Kind::Reload,
            5 => Kind::Stop,
            6 => Kind::TouchDown,
            7 => Kind::TouchMove,
            8 => Kind::TouchUp,
            9 => Kind::Key,
            10 => Kind::Ack,
            11 => Kind::Close,
            12 => Kind::SetZoom,
            13 => Kind::DownloadCancel,
            14 => Kind::SetCookiePolicy,
            15 => Kind::ClearBrowsingData,
            32 => Kind::Frame,
            33 => Kind::Status,
            34 => Kind::Error,
            35 => Kind::KeyboardShow,
            36 => Kind::KeyboardHide,
            37 => Kind::DownloadStarted,
            38 => Kind::DownloadProgress,
            39 => Kind::DownloadFinished,
            40 => Kind::DownloadFailed,
            41 => Kind::DownloadCancelled,
            42 => Kind::BrowsingDataCleared,
            43 => Kind::BrowsingDataFailed,
            _ => return None,
        })
    }

    pub const fn code(self) -> u32 {
        self as u32
    }

    /// Whether the worker is the sender of this kind.
    pub const fn from_worker(self) -> bool {
        self.code() >= 32
    }
}

/// `struct Message`, byte for byte: four words, two signed, then the text.
///
/// Kept as plain data with explicit little-endian encoding rather than a
/// `#[repr(C)]` struct read out of the buffer, so that nothing depends on
/// the host's alignment or endianness rules and a message can be built or
/// inspected without unsafe code.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Message {
    pub magic: u32,
    pub kind: u32,
    pub sequence: u32,
    pub x: i32,
    pub y: i32,
    pub value: u32,
    /// NUL-terminated in every message the worker accepts; the bytes after
    /// the first NUL are ignored by it and zeroed by us.
    pub text: [u8; TEXT_BYTES],
}

impl Default for Message {
    fn default() -> Message {
        Message {
            magic: MAGIC,
            kind: Kind::Status.code(),
            sequence: 0,
            x: 0,
            y: 0,
            value: 0,
            text: [0; TEXT_BYTES],
        }
    }
}

impl Message {
    /// A message of `kind` carrying `text`, cut to fit and always terminated.
    pub fn with_text(kind: Kind, text: &str) -> Message {
        let mut message = Message { kind: kind.code(), ..Message::default() };
        message.set_text(text);
        message
    }

    /// A message of `kind` with the three numeric fields set.
    pub fn numbers(kind: Kind, sequence: u32, x: i32, y: i32, value: u32) -> Message {
        Message { kind: kind.code(), sequence, x, y, value, ..Message::default() }
    }

    /// Replace the text, keeping the terminating NUL: at most 2047 bytes and,
    /// as the worker decodes it as UTF-8, never inside a character.
    pub fn set_text(&mut self, text: &str) {
        self.text = [0; TEXT_BYTES];
        let mut end = text.len().min(TEXT_BYTES - 1);
        while end > 0 && !text.is_char_boundary(end) {
            end -= 1;
        }
        self.text[..end].copy_from_slice(&text.as_bytes()[..end]);
    }

    /// The text up to the first NUL, lossily decoded — a sender that is not
    /// this module can put anything there.
    pub fn text(&self) -> Cow<'_, str> {
        let end = self.text.iter().position(|&b| b == 0).unwrap_or(TEXT_BYTES);
        String::from_utf8_lossy(&self.text[..end])
    }

    /// `Valid(m, true)`: what the worker may send us.
    pub fn valid_from_worker(&self) -> bool {
        if self.magic != MAGIC || !self.text.contains(&0) {
            return false;
        }
        let Some(kind) = Kind::from_code(self.kind) else { return false };
        match kind {
            Kind::Frame => {
                self.value == FRAME_BYTES && self.x == W && self.y == H
            }
            Kind::Status => {
                self.value <= 100 && (0..=1).contains(&self.x) && (0..=1).contains(&self.y)
            }
            Kind::Error => true,
            Kind::KeyboardShow => self.value <= 10,
            Kind::KeyboardHide => true,
            Kind::DownloadStarted
            | Kind::DownloadProgress
            | Kind::DownloadFinished
            | Kind::DownloadFailed
            | Kind::DownloadCancelled => {
                self.sequence > 0 && (0..=100).contains(&self.x) && self.y >= 0
            }
            Kind::BrowsingDataCleared | Kind::BrowsingDataFailed => true,
            _ => false,
        }
    }

    /// `Valid(m, false)`: what we may send the worker.
    pub fn valid_to_worker(&self) -> bool {
        if self.magic != MAGIC || !self.text.contains(&0) {
            return false;
        }
        let Some(kind) = Kind::from_code(self.kind) else { return false };
        match kind {
            Kind::TouchDown | Kind::TouchMove | Kind::TouchUp => {
                self.x >= 0
                    && self.y >= 0
                    && self.x < VIEW_W
                    && self.y < VIEW_H
                    && self.value < 2
            }
            Kind::SetZoom => (50..=300).contains(&self.value),
            Kind::DownloadCancel => self.sequence > 0,
            Kind::SetCookiePolicy => self.value <= 2,
            Kind::Open
            | Kind::Back
            | Kind::Forward
            | Kind::Reload
            | Kind::Stop
            | Kind::Key
            | Kind::Ack
            | Kind::Close
            | Kind::ClearBrowsingData => true,
            _ => false,
        }
    }

    /// The 2072 bytes to put on the socket.
    pub fn encode(&self) -> [u8; MESSAGE_BYTES] {
        let mut out = [0u8; MESSAGE_BYTES];
        out[0..4].copy_from_slice(&self.magic.to_le_bytes());
        out[4..8].copy_from_slice(&self.kind.to_le_bytes());
        out[8..12].copy_from_slice(&self.sequence.to_le_bytes());
        out[12..16].copy_from_slice(&self.x.to_le_bytes());
        out[16..20].copy_from_slice(&self.y.to_le_bytes());
        out[20..24].copy_from_slice(&self.value.to_le_bytes());
        out[24..24 + TEXT_BYTES].copy_from_slice(&self.text);
        out
    }

    /// A message from a datagram, or `None` if it is the wrong length, the
    /// wrong magic, or has no NUL in its text.
    pub fn decode(buf: &[u8]) -> Option<Message> {
        if buf.len() != MESSAGE_BYTES {
            return None;
        }
        let word = |at: usize| u32::from_le_bytes([buf[at], buf[at + 1], buf[at + 2], buf[at + 3]]);
        let mut text = [0u8; TEXT_BYTES];
        text.copy_from_slice(&buf[24..24 + TEXT_BYTES]);
        let message = Message {
            magic: word(0),
            kind: word(4),
            sequence: word(8),
            x: word(12) as i32,
            y: word(16) as i32,
            value: word(20),
            text,
        };
        if message.magic != MAGIC || !message.text.contains(&0) {
            return None;
        }
        Some(message)
    }
}

/// Which cookie the worker's WebKit context accepts.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub enum CookiePolicy {
    /// `ACCEPT_NEVER`.
    Never,
    /// `ACCEPT_NO_THIRD_PARTY`, the worker's default.
    #[default]
    NoThirdParty,
    /// `ACCEPT_ALWAYS`.
    Always,
}

impl CookiePolicy {
    /// The `value` the worker maps back to this policy: 0 never, 1 no third
    /// party, 2 always. The numbering is the worker's, not ours.
    pub const fn value(self) -> u32 {
        match self {
            CookiePolicy::Never => 0,
            CookiePolicy::NoThirdParty => 1,
            CookiePolicy::Always => 2,
        }
    }
}

/// A touch, in the worker's logical viewport (360 × 700), not pixels.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Touch {
    pub x: i32,
    pub y: i32,
    /// Which finger, 0 or 1; the worker validates `value < 2`.
    pub id: u8,
}

/// Everything the host may send.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Out {
    /// Load an address; it still goes through [`address`] in the worker.
    Open(String),
    Back,
    Forward,
    Reload,
    Stop,
    TouchDown(Touch),
    TouchMove(Touch),
    TouchUp(Touch),
    /// One character from the on-screen keyboard. The worker maps it to a
    /// `keyval`: 8 is BackSpace, 13 Return, ASCII keeps its value, anything
    /// else becomes `0x0100_0000 | cp`.
    Key(char),
    /// Acknowledge frame `sequence`. Only ever after the frame is on screen.
    Ack(u32),
    Close,
    /// Zoom, as a percentage the worker accepts from 50 to 300.
    Zoom(u16),
    CancelDownload(u32),
    CookiePolicy(CookiePolicy),
    ClearData,
}

impl Out {
    /// The wire message, or `None` when the worker's `Valid(m, false)` would
    /// reject it (a touch outside the viewport, a zoom out of range).
    pub fn message(&self) -> Option<Message> {
        let message = match self {
            Out::Open(address) => Message::with_text(Kind::Open, address),
            Out::Back => Message::default_kind(Kind::Back),
            Out::Forward => Message::default_kind(Kind::Forward),
            Out::Reload => Message::default_kind(Kind::Reload),
            Out::Stop => Message::default_kind(Kind::Stop),
            Out::TouchDown(t) => touch(Kind::TouchDown, t),
            Out::TouchMove(t) => touch(Kind::TouchMove, t),
            Out::TouchUp(t) => touch(Kind::TouchUp, t),
            Out::Key(c) => Message::numbers(Kind::Key, 0, 0, 0, *c as u32),
            Out::Ack(sequence) => Message::numbers(Kind::Ack, *sequence, 0, 0, 0),
            Out::Close => Message::default_kind(Kind::Close),
            Out::Zoom(percent) => Message::numbers(Kind::SetZoom, 0, 0, 0, *percent as u32),
            Out::CancelDownload(id) => Message::numbers(Kind::DownloadCancel, *id, 0, 0, 0),
            Out::CookiePolicy(policy) => {
                Message::numbers(Kind::SetCookiePolicy, 0, 0, 0, policy.value())
            }
            Out::ClearData => Message::default_kind(Kind::ClearBrowsingData),
        };
        message.valid_to_worker().then_some(message)
    }
}

impl Message {
    fn default_kind(kind: Kind) -> Message {
        Message { kind: kind.code(), ..Message::default() }
    }
}

fn touch(kind: Kind, touch: &Touch) -> Message {
    Message::numbers(kind, 0, touch.x, touch.y, touch.id as u32)
}

/// Where a download has got to.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DownloadStage {
    Started,
    Progress,
    Finished,
    Failed,
    Cancelled,
}

/// One download event from the worker. `total_kib` and `got_kib` are the
/// worker's own units: KiB, not bytes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Download {
    pub id: u32,
    pub stage: DownloadStage,
    pub percent: u8,
    pub total_kib: u64,
    pub got_kib: u64,
    pub name: String,
}

/// Everything the worker may send.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum In {
    /// A frame is complete in `slot`; the host must show it and then
    /// [`Out::Ack`] its sequence.
    Frame { sequence: u32, slot: usize },
    Status { progress: u8, can_back: bool, can_forward: bool, uri: String },
    Error { message: String },
    Keyboard { show: bool, purpose: u32 },
    Download(Download),
    /// `Ok(())` for `kBrowsingDataCleared`, `Err(reason)` for the failure.
    DataCleared(Result<(), String>),
}

impl In {
    /// Decode a worker datagram, or `None` if it is not a valid one.
    pub fn from_message(message: &Message) -> Option<In> {
        if !message.valid_from_worker() {
            return None;
        }
        let kind = Kind::from_code(message.kind)?;
        Some(match kind {
            Kind::Frame => In::Frame {
                sequence: message.sequence,
                slot: (message.sequence % FRAME_SLOTS) as usize,
            },
            Kind::Status => In::Status {
                progress: message.value.min(100) as u8,
                can_back: message.x == 1,
                can_forward: message.y == 1,
                uri: message.text().into_owned(),
            },
            Kind::Error => In::Error { message: message.text().into_owned() },
            Kind::KeyboardShow => In::Keyboard { show: true, purpose: message.value },
            Kind::KeyboardHide => In::Keyboard { show: false, purpose: 0 },
            Kind::DownloadStarted
            | Kind::DownloadProgress
            | Kind::DownloadFinished
            | Kind::DownloadFailed
            | Kind::DownloadCancelled => {
                let stage = match kind {
                    Kind::DownloadStarted => DownloadStage::Started,
                    Kind::DownloadProgress => DownloadStage::Progress,
                    Kind::DownloadFinished => DownloadStage::Finished,
                    Kind::DownloadFailed => DownloadStage::Failed,
                    _ => DownloadStage::Cancelled,
                };
                In::Download(Download {
                    id: message.sequence,
                    stage,
                    percent: message.x.clamp(0, 100) as u8,
                    total_kib: message.y.max(0) as u64,
                    got_kib: message.value as u64,
                    name: message.text().into_owned(),
                })
            }
            Kind::BrowsingDataCleared => In::DataCleared(Ok(())),
            Kind::BrowsingDataFailed => In::DataCleared(Err(message.text().into_owned())),
            _ => return None,
        })
    }
}

/// `Address()`: the worker's address normalisation, reproduced so the UI can
/// preview (and reject) a typed address without a round trip.
///
/// It is deliberately narrow: `aera://start` and `aera://test`, and `http` or
/// `https` after the scheme is filled in. `file:`, `javascript:`, `data:` and
/// anything else with a scheme are refused, as is any control character, any
/// space, and a backslash.
pub fn address(input: &str) -> Option<String> {
    let trimmed = input.trim_matches(' ');
    if trimmed.is_empty() || trimmed.len() > MAX_ADDRESS {
        return None;
    }
    if trimmed == "aera://start" || trimmed == "aera://test" {
        return Some(trimmed.to_owned());
    }
    if trimmed.bytes().any(|b| b <= 0x20 || b == 0x7f || b == b'\\') {
        return None;
    }
    let owned;
    let value: &str = if trimmed.contains("://") {
        trimmed
    } else {
        if trimmed.contains(':') {
            return None;
        }
        owned = format!("https://{trimmed}");
        &owned
    };
    let prefix = if value.starts_with("https://") {
        8
    } else if value.starts_with("http://") {
        7
    } else {
        return None;
    };
    if value.len() >= MAX_NORMALISED {
        return None;
    }
    let rest = &value[prefix..];
    let authority_len = rest.find(['/', '?', '#']).unwrap_or(rest.len());
    let authority = &rest[..authority_len];
    if authority.is_empty() || authority.contains('@') {
        return None;
    }
    Some(value.to_owned())
}

/// A hint for the address bar: where `input` would go, without the strict
/// rejection [`address`] applies to impossible addresses.
pub fn address_hint(input: &str) -> Option<String> {
    let trimmed = input.trim();
    if trimmed.is_empty() {
        return None;
    }
    address(trimmed)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn message_is_the_workers_size() {
        // The header's static_assert, from this side: the encoded form is the
        // only thing that goes on the wire.
        assert_eq!(Message::default().encode().len(), MESSAGE_BYTES);
        assert_eq!(MESSAGE_BYTES, 2072);
        assert_eq!(SHARED_BYTES, 18_144_000);
    }

    #[test]
    fn round_trip_every_host_message() {
        let all = [
            Out::Open("https://example.com/a?b#c".into()),
            Out::Back,
            Out::Forward,
            Out::Reload,
            Out::Stop,
            Out::TouchDown(Touch { x: 0, y: 0, id: 0 }),
            Out::TouchMove(Touch { x: 359, y: 699, id: 1 }),
            Out::TouchUp(Touch { x: 180, y: 350, id: 1 }),
            Out::Key('a'),
            Out::Key('\u{1f600}'),
            Out::Ack(7),
            Out::Close,
            Out::Zoom(50),
            Out::Zoom(300),
            Out::CancelDownload(9),
            Out::CookiePolicy(CookiePolicy::Never),
            Out::CookiePolicy(CookiePolicy::Always),
            Out::ClearData,
        ];
        for out in all {
            let message = out.message().expect("a valid host message");
            let bytes = message.encode();
            let back = Message::decode(&bytes).expect("decode");
            assert_eq!(back, message);
            assert!(back.valid_to_worker());
            // The fields the worker reads back.
            match &out {
                Out::Open(a) => assert_eq!(back.text(), a.as_str()),
                Out::Key(c) => assert_eq!(back.value, *c as u32),
                Out::Ack(seq) => assert_eq!(back.sequence, *seq),
                Out::CancelDownload(id) => assert_eq!(back.sequence, *id),
                Out::Zoom(p) => assert_eq!(back.value, *p as u32),
                _ => {}
            }
        }
    }

    #[test]
    fn rejects_what_the_worker_rejects() {
        assert!(Out::Zoom(49).message().is_none());
        assert!(Out::Zoom(301).message().is_none());
        assert!(Out::TouchDown(Touch { x: 360, y: 0, id: 0 }).message().is_none());
        assert!(Out::TouchDown(Touch { x: 0, y: 700, id: 0 }).message().is_none());
        assert!(Out::TouchDown(Touch { x: 0, y: 0, id: 2 }).message().is_none());
        assert!(Out::CancelDownload(0).message().is_none());

        let mut bad = Message::with_text(Kind::Open, "x");
        bad.magic = 0;
        assert!(!bad.valid_to_worker());
        bad.magic = MAGIC;
        bad.text[0] = b'x';
        for byte in bad.text.iter_mut() {
            *byte = b'x';
        }
        assert!(!bad.valid_to_worker(), "no NUL in text");
    }

    #[test]
    fn decodes_worker_messages() {
        let frame = Message::numbers(Kind::Frame, 3, W, H, FRAME_BYTES);
        assert_eq!(
            In::from_message(&frame),
            Some(In::Frame { sequence: 3, slot: 1 })
        );
        let frame = Message::numbers(Kind::Frame, 4, W, H, FRAME_BYTES);
        assert_eq!(In::from_message(&frame), Some(In::Frame { sequence: 4, slot: 0 }));

        let mut status = Message::numbers(Kind::Status, 0, 1, 0, 42);
        status.set_text("https://example.com/");
        assert_eq!(
            In::from_message(&status),
            Some(In::Status {
                progress: 42,
                can_back: true,
                can_forward: false,
                uri: "https://example.com/".into()
            })
        );

        let mut download = Message::numbers(Kind::DownloadProgress, 5, 37, 4096, 512);
        download.set_text("x.zip");
        match In::from_message(&download).unwrap() {
            In::Download(d) => {
                assert_eq!(d.id, 5);
                assert_eq!(d.stage, DownloadStage::Progress);
                assert_eq!(d.percent, 37);
                assert_eq!(d.total_kib, 4096);
                assert_eq!(d.got_kib, 512);
                assert_eq!(d.name, "x.zip");
            }
            other => panic!("{other:?}"),
        }

        // A frame with the wrong geometry is not a frame.
        let bad = Message::numbers(Kind::Frame, 1, 100, 100, FRAME_BYTES);
        assert_eq!(In::from_message(&bad), None);
        // Nor is a status out of range.
        let bad = Message::numbers(Kind::Status, 0, 0, 0, 101);
        assert_eq!(In::from_message(&bad), None);
        // Nor is a host kind coming from the worker.
        assert_eq!(In::from_message(&Message::numbers(Kind::Close, 0, 0, 0, 0)), None);
    }

    #[test]
    fn text_is_terminated_and_cut_on_a_boundary() {
        let long = "é".repeat(1500); // 3000 bytes
        let message = Message::with_text(Kind::Open, &long);
        assert_eq!(message.text[TEXT_BYTES - 1], 0);
        let text = message.text();
        assert!(text.len() <= TEXT_BYTES - 1);
        assert!(long.starts_with(text.as_ref()));
        // Lossy on the way back, never a panic.
        let mut raw = Message::with_text(Kind::Open, "ok");
        raw.text[..4].copy_from_slice(&[0xff, 0xfe, 0x41, 0]);
        assert!(raw.text().contains('\u{fffd}'));
    }

    #[test]
    fn address_normalisation_matches_the_worker() {
        assert_eq!(address("  https://example.com  ").as_deref(), Some("https://example.com"));
        assert_eq!(address("example.com").as_deref(), Some("https://example.com"));
        assert_eq!(address("example.com/a?b#c").as_deref(), Some("https://example.com/a?b#c"));
        assert_eq!(address("http://example.com").as_deref(), Some("http://example.com"));
        assert_eq!(address("aera://start").as_deref(), Some("aera://start"));
        assert_eq!(address("aera://test").as_deref(), Some("aera://test"));

        for refused in [
            "",
            "   ",
            "file:///etc/passwd",
            "javascript:alert(1)",
            "data:text/html,hi",
            "view-source:https://example.com",
            "https://exa mple.com",
            "https://example.com\\x",
            "https://example.com/\x7f",
            "https://user@example.com/",
            "https://",
            "https://?q",
            // No scheme but a colon: the worker refuses rather than guessing.
            "localhost:8080",
            "aera://other",
        ] {
            assert_eq!(address(refused), None, "{refused:?} must be refused");
        }
        assert_eq!(address(&"a".repeat(2041)), None);
        assert_eq!(address(&format!("https://example.com/{}", "a".repeat(2030))), None);
        // 2040 bytes is fine, just.
        let ok = format!("https://{}", "a".repeat(2032));
        assert_eq!(address(&ok), Some(ok.clone()));
    }
}
