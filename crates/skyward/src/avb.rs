//! AVB's checks, out of the vbmeta partitions: the flags in the header of
//! each slot's vbmeta image, which an unlocked bootloader honours by not
//! checking. What it writes, it reads back to see it landed. A locked
//! bootloader refuses the change — a phone that took it would not boot.

use anyhow::{ensure, Context, Result};
use skyward_ui::lang::Lang;
use std::fs::{File, OpenOptions};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::Path;

/// A vbmeta image's header, its first bytes: the flags a big-endian 32-bit
/// word, 120 bytes in, as avbctl reads them.
const HEADER_LEN: usize = 256;
const MAGIC: &[u8; 4] = b"AVB0";
const FLAGS_AT: u64 = 120;
/// Both hashes off: bit 0 turns the hashtree (dm-verity) off, bit 1 turns
/// verification (the bootloader's checking) off.
const DISABLED: u32 = 0b11;

/// Turn AVB's checks off over every vbmeta partition the phone has, in both
/// slots: what became of each, one line each, and whether they all gave up
/// their checks. A locked bootloader is told, and nothing is written.
pub fn disable(lang: Lang) -> (Vec<String>, bool) {
    let locked = skyward_sys::prop("ro.boot.vbmeta.device_state").as_deref() == Some("locked");
    let mut lines = Vec::new();
    let mut ok = true;
    let mut attempted = 0u32;
    for name in ["vbmeta", "vbmeta_system", "vbmeta_vendor", "vbmeta_dlkm"] {
        for suffix in ["_a", "_b"] {
            let path = Path::new(skyward_block::BY_NAME).join(format!("{name}{suffix}"));
            if !path.exists() {
                continue;
            }
            attempted += 1;
            if locked {
                lines.push(locked_line(lang, &format!("{name}{suffix}")));
                ok = false;
                continue;
            }
            match patch(&path, &format!("{name}{suffix}"), lang) {
                Ok(line) => lines.push(line),
                Err(e) => {
                    ok = false;
                    lines.push(failed_line(lang, &format!("{name}{suffix}"), &format!("{e:#}")));
                }
            }
        }
    }
    if attempted == 0 {
        ok = false;
        lines.push(match lang {
            Lang::Hans => "没有找到 vbmeta 分区。".into(),
            Lang::Hant => "沒有找到 vbmeta 分割區。".into(),
            Lang::En => "No vbmeta partition was found.".into(),
            _ => "No vbmeta partition was found.".into(),
        });
    }
    (lines, ok)
}

/// Set the flags of the vbmeta image at the start of `path` to `DISABLED`,
/// leaving the rest of it as it was, and read them back.
fn patch(path: &Path, name: &str, lang: Lang) -> Result<String> {
    let mut header = [0; HEADER_LEN];
    let mut file = File::open(path).with_context(|| format!("打开 {name}"))?;
    file.read_exact(&mut header).with_context(|| format!("读取 {name} 的 vbmeta 头"))?;
    ensure!(header.starts_with(MAGIC), "{name} 的头不是 vbmeta 的（{:02x?}）", &header[..4]);
    let flags = u32::from_be_bytes(header[FLAGS_AT as usize..FLAGS_AT as usize + 4].try_into().expect("four bytes"));
    match flags & DISABLED == DISABLED {
        true => Ok(match lang {
            Lang::Hans => format!("{name}：校验已经去除，无需更改。"),
            Lang::Hant => format!("{name}：校驗已經去除，無需更改。"),
            Lang::En => format!("{name}: the checks were already off; nothing was written."),
            _ => format!("{name}: the checks were already off; nothing was written."),
        }),
        false => {
            let mut file = OpenOptions::new().read(true).write(true).open(path).with_context(|| format!("打开 {name} 以写入"))?;
            file.seek(SeekFrom::Start(FLAGS_AT)).context("seek to the flags")?;
            file.write_all(&(flags | DISABLED).to_be_bytes()).context("write the flags")?;
            file.sync_all().context("flush the flags")?;
            // What was written is what is there, or the partition is named.
            let mut back = [0; 4];
            file.seek(SeekFrom::Start(FLAGS_AT)).context("seek to the flags")?;
            file.read_exact(&mut back).context("read the flags back")?;
            ensure!(u32::from_be_bytes(back) & DISABLED == DISABLED, "{name} 读回的 flags 不是 {DISABLED}（{:#x}）", u32::from_be_bytes(back));
            Ok(match lang {
                Lang::Hans => format!("{name}：AVB 校验已去除（flags {:#x} → {:#x}）。", flags, flags | DISABLED),
                Lang::Hant => format!("{name}：AVB 校驗已去除（flags {:#x} → {:#x}）。", flags, flags | DISABLED),
                Lang::En => format!("{name}: AVB checks disabled (flags {:#x} → {:#x}).", flags, flags | DISABLED),
                _ => format!("{name}: AVB checks disabled (flags {:#x} → {:#x}).", flags, flags | DISABLED),
            })
        }
    }
}

fn locked_line(lang: Lang, name: &str) -> String {
    match lang {
        Lang::Hans => format!("{name}：Bootloader 已锁定，未写入。"),
        Lang::Hant => format!("{name}：Bootloader 已鎖定，未寫入。"),
        Lang::En => format!("{name}: the bootloader is locked; nothing was written."),
        _ => format!("{name}: the bootloader is locked; nothing was written."),
    }
}

fn failed_line(lang: Lang, name: &str, why: &str) -> String {
    match lang {
        Lang::Hans => format!("{name}：未能去除 AVB 校验 — {why}"),
        Lang::Hant => format!("{name}：未能去除 AVB 校驗 — {why}"),
        Lang::En => format!("{name}: could not disable AVB — {why}"),
        _ => format!("{name}: could not disable AVB — {why}"),
    }
}
