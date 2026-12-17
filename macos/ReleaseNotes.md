Site Audit for Apple silicon requires macOS 15 or later.

- Large sitemap inventories use less memory and export the same data as compact JSON.
- Native crawls reuse connections across batches. Repeat scans store compressed HTTP caches without skipping validation.
- Dense Site Explorer reports open faster and take up less space. Technical evidence loads on demand while remaining searchable and directly linkable.
- Scan history uses smaller, lossless archives and faster streaming exports. Existing saved scans still open. Export any new scans as JSON or portable .siteaudit bundles before downgrading.

Browser scans use a temporary Chromium profile. Safari is not supported as a scan browser.

Accessibility checks bundle [axe-core 4.12.1 source](https://github.com/dequelabs/axe-core/tree/v4.12.1) under the Mozilla Public License 2.0.
