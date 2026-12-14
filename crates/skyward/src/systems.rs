//! The second system's work for the pages, on a thread of its own so the
//! screen goes on while the boot partitions are written: the systems read,
//! a switch between them, and the second system removed, one task after
//! another, each ending with the systems read again.

use anyhow::{ensure, Context, Result};
use skyward_systems::{install, Overview, State, Who};
use skyward_vab::Slot;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::os::fd::RawFd;
use std::sync::mpsc::{self, Sender};

pub enum Task {
    /// Read the systems.
    Read,
    /// Finish a switch cut off before, where there is one.
    Resume,
    /// Have this system start next.
    Switch(Who),
    /// Have the system a request in misc names start next: the installed
    /// one by a word, the second by its id.
    SwitchNamed(String),
    /// Remove the second system.
    Remove,
}

pub enum Event {
    /// A switch cut off before was finished: this system starts next.
    Resumed(Who),
    /// A switch cut off before could not be finished, and why.
    NotResumed(String),
    /// A switch went through: this system starts next.
    Switched(Who),
    /// The task failed, and why.
    Failed(String),
    /// The systems as read once the task ended, or why they could not be;
    /// every task ends with them.
    Read(Result<Overview, String>),
}

/// The slot the bootloader starts next, as the phone's boot control holds
/// it.
pub fn next_slot() -> Result<Slot> {
    let (binder, hardware) = (skyward_binder::driver::Binder::open()?, skyward_binder::driver::Binder::hardware()?);
    let control = skyward_vab::boot::BootControl::open(&binder, &hardware)?;
    Ok(control.slots()?.active)
}

/// The systems as they are now: the installed one named by its build's
/// properties, its version by `version_prop`, whether its vendor_boot or
/// dtbo in the slot that starts next changed since the second system was
/// installed, and what the boot partitions hold, which are those of the
/// slot the phone started from where nothing is kept of them.
fn read(version_prop: &str, foreign_slot: Option<&skyward_config::OtherSlot>) -> Result<Overview> {
    let current = skyward_vab::current_slot()?.context("not an A/B phone")?;
    let props = skyward_info::installed_props(current)?;
    let state = install::state()?;
    let changed = match state.system {
        Some(_) => install::changed(&state, next_slot()?)?,
        None => false,
    };
    let held = install::held(&state, current)?;
    let mut overview = install::overview(&state, skyward_systems::installed_name(&props, version_prop), changed, held);
    // A system Skyward did not install, in the other slot: the bootloader
    // starts it by the slot alone, so the page lists it as the other system
    // and switching writes no boot image.
    if overview.other.is_none()
        && let Some(cfg) = foreign_slot
    {
        let next = next_slot();
        match foreign(cfg, next.as_ref().ok().copied()) {
            Ok(Some((other, starts))) => {
                let _ = skyward_sys::kmsg(&format!("the other slot holds {} at {}, starting {} next", other.name, other.slot.as_deref().unwrap_or("?"), if starts { "it is" } else { "it is not" }));
                overview.other_starts = starts;
                overview.other = Some(other);
            }
            Ok(None) => {
                let _ = skyward_sys::kmsg(&format!("the other slot holds no system the configuration names (next slot {:?})", next.as_ref().map(|s| s.letter())));
            }
            Err(e) => {
                let _ = skyward_sys::kmsg(&format!("the other slot could not be read: {e:#}"));
            }
        }
    }
    Ok(overview)
}

/// The system the phone keeps in its other slot, where the configuration
/// names one and the slot holds it: the partitions it is installed on are
/// there, and its boot image holds a kernel as small as a UEFI payload's,
/// which the installed system's is not. Whether it is the one that starts
/// next goes with it.
fn foreign(cfg: &skyward_config::OtherSlot, next: Option<Slot>) -> Result<Option<(skyward_systems::Other, bool)>> {
    let slot = Slot::from_suffix(&format!("_{}", cfg.slot)).with_context(|| format!("{} is not a slot", cfg.slot))?;
    for name in &cfg.partitions {
        let at = Path::new("/dev/block/by-name").join(name);
        if !at.exists() {
            let _ = skyward_sys::kmsg(&format!("the other slot holds {} but {name} is not there", cfg.name));
            return Ok(None);
        }
    }
    let boot = PathBuf::from(format!("/dev/block/by-name/boot{}", slot.suffix()));
    if !boot.exists() {
        let _ = skyward_sys::kmsg(&format!("{} is not there", boot.display()));
        return Ok(None);
    }
    let mut head = [0u8; 16];
    let read = std::fs::File::open(&boot).with_context(|| format!("open {}", boot.display()))?.read_exact(&mut head);
    if read.is_err() || head[..8] != *b"ANDROID!" {
        let _ = skyward_sys::kmsg(&format!("{} does not start with ANDROID!", boot.display()));
        return Ok(None);
    }
    let kernel = u32::from_le_bytes([head[8], head[9], head[10], head[11]]);
    if let Some(max) = cfg.max_kernel
        && kernel >= max
    {
        let _ = skyward_sys::kmsg(&format!("{} holds a {kernel} byte kernel, not a UEFI payload", boot.display()));
        return Ok(None);
    }
    let other = skyward_systems::Other {
        id: format!("other-slot-{}", cfg.slot),
        name: cfg.name.clone(),
        version: cfg.version.clone().unwrap_or_else(|| format!("Slot {}", slot.letter())),
        size: 0,
        foreign: true,
        slot: Some(slot.letter().to_string()),
    };
    Ok(Some((other, next == Some(slot))))
}

/// The system whose boot set is in the boot partitions.
fn starting(state: &State) -> Who {
    match state.occupied {
        Some(_) => Who::Other,
        None => Who::Installed,
    }
}

/// Finish a switch cut off before, where there was one, and say which
/// system starts next then.
fn resume() -> Result<Option<Who>> {
    Ok(match install::resume()? {
        true => Some(starting(&install::state()?)),
        false => None,
    })
}

/// Have `to` start next, once a switch cut off before is finished; a
/// system that starts already is left as it is.
///
/// A system in the other slot that Skyward did not install has no boot set
/// of Skyward's to write, and must not have one written over it: the slot
/// is switched by the boot control's own choice alone, which writes misc
/// and no boot image. The Mu UEFI payload in slot B would not survive the
/// installed system's boot set being written into it.
fn switch(to: Who, foreign_slot: Option<&skyward_config::OtherSlot>) -> Result<Who> {
    let state = install::state()?;
    if state.system.is_none()
        && let Some(cfg) = foreign_slot
    {
        let slot = match to {
            Who::Other => {
                let slot = Slot::from_suffix(&format!("_{}", cfg.slot)).with_context(|| format!("{} is not a slot", cfg.slot))?;
                ensure!(foreign(cfg, Some(slot))?.is_some(), "{} is not installed in slot {}", cfg.name, slot.letter());
                slot
            }
            Who::Installed => skyward_vab::current_slot()?.context("not an A/B phone")?,
        };
        set_active(slot)?;
        return Ok(to);
    }
    install::resume()?;
    if starting(&install::state()?) == to {
        return Ok(to);
    }
    install::switch_to(next_slot()?, to)?;
    Ok(to)
}

/// Have the bootloader start `slot` next, writing the boot control alone.
fn set_active(slot: Slot) -> Result<()> {
    let update = skyward_vab::snapshot_state()?;
    ensure!(update == skyward_vab::SnapshotState::None, "an update is in flight ({update:?}), and it set the slot it needs");
    let (binder, hardware) = (skyward_binder::driver::Binder::open()?, skyward_binder::driver::Binder::hardware()?);
    let control = skyward_vab::boot::BootControl::open(&binder, &hardware)?;
    control.set_active(slot)?;
    skyward_sys::kmsg(&format!("slot {} starts next", slot.letter()))?;
    Ok(())
}

/// What a switch tells: the system it went to, or why it did not go.
fn switched(done: Result<Who>) -> Event {
    match done {
        Ok(to) => Event::Switched(to),
        Err(e) => Event::Failed(format!("{e:#}")),
    }
}

/// The system a request in misc names.
fn named(name: &str) -> Result<Who> {
    Who::named(name, &install::state()?).with_context(|| format!("no system named {name:?} is installed"))
}

/// The work on the systems, from a thread of its own.
pub struct Worker {
    /// The thread ends once it has no more tasks to take: this end goes
    /// before the thread is waited for, being the field before it.
    tasks: Sender<Task>,
    /// The tasks sent and not yet ended.
    pending: usize,
    worker: skyward_sys::worker::Worker<Event>,
}

impl Worker {
    /// Start the thread; `version_prop` is the build property naming the
    /// installed system's version, as the phone's configuration says.
    pub fn start(version_prop: String, other_slot: Option<skyward_config::OtherSlot>) -> Result<Worker> {
        let (tasks, todo) = mpsc::channel::<Task>();
        let worker = skyward_sys::worker::Worker::start("systems", move |tell| {
            for task in todo {
                let told = match task {
                    Task::Read => None,
                    Task::Resume => match resume() {
                        Ok(resumed) => resumed.map(Event::Resumed),
                        Err(e) => Some(Event::NotResumed(format!("{e:#}"))),
                    },
                    Task::Switch(to) => Some(switched(switch(to, other_slot.as_ref()))),
                    Task::SwitchNamed(name) => Some(switched(named(&name).and_then(|to| switch(to, other_slot.as_ref())))),
                    Task::Remove => install::remove().err().map(|e| Event::Failed(format!("{e:#}"))),
                };
                if let Some(event) = told {
                    tell.tell(event);
                }
                tell.tell(Event::Read(read(&version_prop, other_slot.as_ref()).map_err(|e| format!("{e:#}"))));
            }
        })?;
        Ok(Worker { tasks, pending: 0, worker })
    }

    pub fn send(&mut self, task: Task) {
        self.tasks.send(task).expect("the systems' worker takes tasks while the screen holds it");
        self.pending += 1;
    }

    /// Readable while events wait.
    pub fn fd(&self) -> RawFd {
        self.worker.fd()
    }

    /// Whether a task is under way or waiting.
    pub fn busy(&self) -> bool {
        self.pending > 0
    }

    /// The events since the last call.
    pub fn events(&mut self) -> Vec<Event> {
        let events = self.worker.events();
        self.pending -= events.iter().filter(|e| matches!(e, Event::Read(_))).count();
        events
    }
}
