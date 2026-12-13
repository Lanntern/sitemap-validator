Site Audit for Apple silicon requires macOS 15 or later.

- Use Prepare retest on eligible findings to review affected pages before scanning. Copy task sends one finding to the clipboard. J and K move through visible issues.
- Category and severity filters are remembered per site. Compare matching scans to see new external origins, changed sitemap dates, and identical assets that received new URLs.
- Deep scans check scroll stalls, responsive images, text spacing, live regions, storage and similar content. Open Time by check to investigate slow scans.
- Optimization trials can delay an external script, test system fonts and adjust image priority. Inconclusive timings are collapsed. Trials can add up to 90 visits.
- Test marked staging controls is off by default. It clicks marked buttons, runs search and tests consent in separate browser sessions. Only enable it on a disposable test site. See [staging hooks](https://github.com/Lanntern/sitemap-validator#disposable-staging-sites-only).

Accessibility checks bundle [axe-core 4.12.1 source](https://github.com/dequelabs/axe-core/tree/v4.12.1) under the Mozilla Public License 2.0.
