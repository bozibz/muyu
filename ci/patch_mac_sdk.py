"""Point pins/kernel-build.lock.toml [mac_sdk] at the staged macOS SDK (public 26.1 pin)."""
import hashlib
import re
import sys
from pathlib import Path

sdk = Path(sys.argv[1])
sha = hashlib.sha256((sdk / "SDKSettings.json").read_bytes()).hexdigest()
lock = Path("pins/kernel-build.lock.toml")
text = lock.read_text()
match = re.search(r"\[mac_sdk\][^\[]*", text, re.S)
if not match:
    raise SystemExit("missing [mac_sdk] section")
block = match.group(0)
block = re.sub(r'directory = "[^"]*"', f'directory = "{sdk.name}"', block)
block = re.sub(r'settings_sha256 = "[^"]*"', f'settings_sha256 = "{sha}"', block)
lock.write_text(text[:match.start()] + block + text[match.end():])
print(f"mac_sdk -> {sdk.name} settings_sha256={sha}")
