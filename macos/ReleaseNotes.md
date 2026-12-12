Site Audit for Apple silicon requires macOS 15 or later. This build is ad hoc signed.

- **Strict page audit** grades cold browser timings, layout shifts, and static asset caching against stricter budgets.
- Bundled axe-core checks rendered accessibility and shows failed selectors, rule guidance, and manual-review items.
- The copy checker flags likely English typos and inconsistent dates across sampled pages. It supports a local typo dictionary and an explicit date format.

Accessibility checks bundle [axe-core 4.12.1 source](https://github.com/dequelabs/axe-core/tree/v4.12.1) under the Mozilla Public License 2.0.
