//! The Magisk/KernelSU modules the installed system keeps under
//! /data/adb/modules. The recovery only reads their descriptions and writes
//! the small flag files Magisk and KernelSU use; the next boot does the rest.

use anyhow::{Context, Result};
use skyward_ui::app::ModuleEntry;
use std::collections::BTreeMap;
use std::fs;
use std::io::ErrorKind;
use std::path::Path;

/// Where the installed system keeps its modules.
const ROOT: &str = "/data/adb/modules";

fn field(fields: &BTreeMap<String, String>, name: &str) -> String {
    fields.get(name).cloned().unwrap_or_default()
}

/// The modules found, named by their `module.prop` files.
pub fn list() -> Result<Vec<ModuleEntry>> {
    let mut out = Vec::new();
    let entries = match fs::read_dir(ROOT) {
        Ok(entries) => entries,
        Err(e) if e.kind() == ErrorKind::NotFound => return Ok(out),
        Err(e) => return Err(e).with_context(|| format!("read {ROOT}")),
    };
    for entry in entries {
        let entry = entry.with_context(|| format!("read {ROOT}"))?;
        if !entry.file_type().with_context(|| format!("stat {}", entry.path().display()))?.is_dir() {
            continue;
        }
        let path = entry.path();
        let prop = path.join("module.prop");
        let text = match fs::read_to_string(&prop) {
            Ok(text) => text,
            Err(e) if e.kind() == ErrorKind::NotFound => continue,
            Err(e) => return Err(e).with_context(|| format!("read {}", prop.display())),
        };
        let mut fields = BTreeMap::new();
        for line in text.lines() {
            if let Some((key, value)) = line.split_once('=') {
                fields.insert(key.trim().to_string(), value.trim().to_string());
            }
        }
        out.push(ModuleEntry {
            id: field(&fields, "id"),
            name: {
                let name = field(&fields, "name");
                if name.is_empty() { entry.file_name().to_string_lossy().into_owned() } else { name }
            },
            version: field(&fields, "version"),
            author: field(&fields, "author"),
            description: field(&fields, "description"),
            enabled: !path.join("disable").exists(),
            removal_pending: path.join("remove").exists(),
            path: path.display().to_string(),
        });
    }
    out.sort_by(|a, b| a.name.cmp(&b.name));
    Ok(out)
}

/// Add or take away the `disable` flag of a module folder.
pub fn set_disabled(path: &str, disable: bool) -> Result<()> {
    let flag = Path::new(path).join("disable");
    if disable {
        if !flag.exists() {
            fs::write(&flag, "").with_context(|| format!("write {}", flag.display()))?;
        }
    } else if flag.exists() {
        fs::remove_file(&flag).with_context(|| format!("remove {}", flag.display()))?;
    }
    Ok(())
}

/// Mark a module for removal. Magisk and KernelSU take it away at the next
/// boot, so nothing is deleted from under the installed system here.
pub fn mark_removed(path: &str) -> Result<()> {
    let flag = Path::new(path).join("remove");
    if !flag.exists() {
        fs::write(&flag, "").with_context(|| format!("write {}", flag.display()))?;
    }
    Ok(())
}
