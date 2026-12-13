Site Audit for Apple silicon requires macOS 15 or later.

- Start a fresh browser quality scan to see initial requests, transferred bytes and Set-Cookie response counts by origin. Run conditions now show the connection protocol and certificate lifetime when available.
- Deep scans check five viewport widths, form labels and autofill, keyboard order, language direction, selected structured data fields, service worker scope and repeated memory growth.
- Review up to five priority issues. Delivery checks now cover additional cookie flags, cross-origin policy values and broad permissions.
- Apply project budgets and expiring exceptions to saved scans with the CLI. Export only new or escalated issues as SARIF for CI.

Deep scans can activate interactive controls. Use a test deployment for sites where controls have side effects.

Accessibility checks bundle [axe-core 4.12.1 source](https://github.com/dequelabs/axe-core/tree/v4.12.1) under the Mozilla Public License 2.0.
