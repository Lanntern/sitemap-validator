Site Audit for Apple silicon requires macOS 15 or later.

- Turn on **Test optimizations on the first page** in the browser quality settings. Compare single changes in three pairs of disposable browser sessions. Inspect timing ranges, possible breakage and screenshots before editing your site.
- Explore the request waterfall, render blockers, long frames, shifted elements, font faces, image sizing estimates and return-visit savings.
- Compare matching deep scans visually. Search with Command-K, inspect images with Quick Look and copy individual findings.
- Use the chart button to track issues and slowest median LCP across comparable scans. Previous durations inform scan time estimates.
- Use route budgets and the local MCP server from the CLI.

Trials can add up to 36 real page visits. Deep checks can operate controls. Use a test deployment for sites with side effects. Screenshots may contain sensitive content. Review reports before sharing.

Accessibility checks bundle [axe-core 4.12.1 source](https://github.com/dequelabs/axe-core/tree/v4.12.1) under the Mozilla Public License 2.0.
