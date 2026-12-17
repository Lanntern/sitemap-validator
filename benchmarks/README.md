# Performance benchmarks

Build the two revisions with identical compiler flags and native dependencies.
Run these on Linux or macOS with Python 3.11+ and avoid competing work on the
machine. The scripts alternate the before/after order and report median wall
time, child CPU time, and peak resident memory. They fail if equivalent scan
reports differ or an archive does not restore the original bytes.

```sh
python3 benchmarks/workloads.py --before /path/to/old/site-audit --after build/site-audit
python3 benchmarks/workloads.py --before /path/to/old/site-audit --after build/site-audit \
  --snapshot /path/to/sitemap.xml --keep-inventory /tmp/site-audit-baseline.json
python3 benchmarks/archive.py --before /path/to/old/site-audit --after build/site-audit \
  --report /tmp/site-audit-baseline.json
# Requires Python Playwright and a Chromium executable.
python3 benchmarks/report.py --before /path/to/old/site-audit --after build/site-audit \
  --chrome /path/to/chromium
```

- **Inventory replay:** use a downloaded XML URL set (or its gzip file). Good
  examples: [Git](https://git-scm.com/sitemap.xml),
  [MDN English](https://developer.mozilla.org/sitemaps/en-us/sitemap.xml.gz), and
  [Python docs](https://docs.python.org/sitemap.xml). The server rewrites only
  the source origin to loopback and doesn't crawl the real site. Snapshots can
  change; the output records the unmodified XML digest.
- **Native scans:** without a snapshot, the deterministic local fixture runs a
  large sitemap inventory, a cold sample, a validator-warm sample, and a
  narrow reachability crawl. Response bytes include HTTP response headers and
  payload, not request headers, TCP/IP, or TLS. No browser pages are launched.
  Do not treat fewer connections as the same percentage of bytes saved.
- **Archive:** the same JSON file is sealed, sealed again with the first scan
  as a deduplication peer, and restored. Logical and allocated bytes count
  each hard-linked file once. Archive timings exclude preparing the input.
  Include a representative screenshot-heavy report as well as a large native
  report before drawing conclusions about cold-seal performance.

- **Browser report:** generate fixture-shaped reports with either deeply nested
  a11y evidence or 240,000 Explorer edges. Measure local HTML startup in actual
  headless Chromium. Report the first finding search and first Pages reveal
  separately so work deferred from Overview does not disappear from the benchmark.
  Sampled peak JS heap is the largest of the opening, search, Pages, and Links
  checkpoints, not all browser RAM or a continuous maximum. Renderer task duration
  is not total system CPU.

Small runs are sensitive to machine load. CI asserts result integrity and
structural limits (e.g. connection counts, compressed cache behavior) rather
than enforcing noisy millisecond timings.
