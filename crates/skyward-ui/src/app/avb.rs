//! The page that turns AVB's checks off over the vbmeta partitions.

use super::*;

/// Removing AVB's checks, as its page shows it: what became of each partition
/// the phone has, and whether they all gave up their checks.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct AvbOutcome {
    /// One line each: what the work made of that partition.
    pub lines: Vec<String>,
    /// Whether every partition it tried gave up its checks.
    pub ok: bool,
}

impl App {
    /// Removing AVB's checks has ended: its page says how, as the lines
    /// the work left.
    pub fn avb_ended(&mut self, lines: Vec<String>, ok: bool, now: u64) {
        self.state.avb = Some(AvbOutcome { lines, ok });
        self.wake(now);
        self.refresh();
    }
}
