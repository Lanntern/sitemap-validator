Site Audit for Apple silicon requires macOS 15 or later.

- Start a fresh strict audit for cold and warm medians, run conditions, visible contrast checks in both schemes and local overlay suppression. Near misses within 5% of the strict timing target do not lose points.
- Compare reports to see new or worsened findings first. Review cause groups, confidence estimates and reproduction steps.
- Review CDN hit rates, provider-managed resources, noindex exclusions, header budgets and validator behavior.
- Deep scans add mouse, keyboard and touch probes, a throttled profile, idle paint and layout observations, reduced motion and forced colors, content changes, code coverage and API failure checks.

Deep scans take longer and may activate interactive controls. Use a test deployment for sites where controls have side effects. Lab input timings are not field INP. See the README for sampling limits and interpretation.

Accessibility checks bundle [axe-core 4.12.1 source](https://github.com/dequelabs/axe-core/tree/v4.12.1) under the Mozilla Public License 2.0.
