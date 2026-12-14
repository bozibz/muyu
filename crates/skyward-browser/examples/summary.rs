//! Print what a runtime package holds, as the installer checks it.
//!
//! `cargo run -p skyward-browser --example summary -- path/to/runtime.zst`

fn main() -> anyhow::Result<()> {
    let path = std::env::args().nth(1).expect("a runtime package");
    let summary = skyward_browser::runtime::verify(std::path::Path::new(&path))?;
    println!("{summary:?}");
    if let Some(dest) = std::env::args().nth(2) {
        let dest = std::path::PathBuf::from(dest);
        if dest.exists() {
            std::fs::remove_dir_all(&dest)?;
        }
        let expanded = skyward_browser::runtime::expand(std::path::Path::new(&path), &dest)?;
        println!("expanded {expanded:?} into {}", dest.display());
    }
    Ok(())
}
