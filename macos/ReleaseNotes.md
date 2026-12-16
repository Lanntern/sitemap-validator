## Updates

- Windows and macOS now have separate signed update feeds. This combined release moves current installations onto the new feeds so future updates can ship independently.
- Windows updates continue to use matching binary deltas and keep the previous working build available for rollback.

## Build and release workflow

- Linux and Windows results can be reused independently when the tested source tree matches the merged tree.
- Focused report and WinUI checks give faster feedback. Installer and rollback checks run for packaging changes and releases.
- Verified release packages can be promoted from a candidate run on the same release commit.

[Windows x64 Setup](https://github.com/Lanntern/sitemap-validator/releases/download/v0.4.11/Site-Audit-Windows-x64-Setup.exe) · [macOS for Apple silicon](https://github.com/Lanntern/sitemap-validator/releases/download/v0.4.11/Site-Audit-macOS-arm64.zip)
