Site Audit for Apple silicon requires macOS 15 or later.

- Browser checks and Strict page audit use Chrome for Testing or chrome-headless-shell on macOS. This keeps everyday browsers and their updaters out of scans. Choose the testing browser in Settings → General. Regular audits still run without it.
- Shared cache warnings appear once with links to the pages where they were observed. Same-site links use paths, and audit evidence is presented as readable fields.
- A signed delta is available for compatible earlier builds. The signed full ZIP is also available for manual installation.

Accessibility checks bundle [axe-core 4.12.1 source](https://github.com/dequelabs/axe-core/tree/v4.12.1) under the Mozilla Public License 2.0.
