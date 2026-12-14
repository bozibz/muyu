//! The Magisk/KernelSU modules the installed system keeps, as the module
//! manager page shows them. The runtime reads and changes the files; this
//! module holds only what is shown and the work asked of it.

use super::*;

/// One module in /data/adb/modules, as its `module.prop` names it.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ModuleEntry {
    pub id: String,
    pub name: String,
    pub version: String,
    pub author: String,
    pub description: String,
    /// A `disable` file in the module's folder keeps it from being used.
    pub enabled: bool,
    /// A `remove` file asks the installed system to take it away at boot.
    pub removal_pending: bool,
    /// The module's folder, for the files the runtime changes.
    pub path: String,
}

impl App {
    /// The list the runtime last read, or why it could not.
    pub fn set_modules(&mut self, result: Result<Vec<ModuleEntry>, String>, now: u64) {
        self.state.modules = Some(result);
        self.state.modules_loading = false;
        self.dirty = true;
        self.wake(now);
    }

    /// Say the runtime is reading the modules folder.
    pub fn modules_loading(&mut self, now: u64) {
        self.state.modules_loading = true;
        self.state.modules = None;
        self.dirty = true;
        self.wake(now);
    }

    /// Toggle the module at `index`, returning the file work to do.
    pub(super) fn module_toggle(&mut self, index: usize, _now: u64) -> Vec<Effect> {
        let Some(Ok(modules)) = &self.state.modules else { return Vec::new() };
        let Some(module) = modules.get(index) else { return Vec::new() };
        vec![Effect::ModuleToggle { path: module.path.clone(), disable: module.enabled }, Effect::ReadModules]
    }

    /// Mark the module at `index` for removal at the next boot.
    pub(super) fn module_uninstall(&mut self, index: usize, now: u64) -> Vec<Effect> {
        let Some(Ok(modules)) = &self.state.modules else { return Vec::new() };
        let Some(module) = modules.get(index) else { return Vec::new() };
        let path = module.path.clone();
        let l = self.state.lang;
        self.say(l.pick(tri("已标记卸载，重启后生效", "已標記解除安裝，重啟後生效", "Marked for removal on next boot")), now);
        vec![Effect::ModuleUninstall { path }, Effect::ReadModules]
    }
}
