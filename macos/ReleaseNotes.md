Site Audit 0.4.5 introduces the portable Windows x64 build alongside the Apple silicon build.

- On Windows, extract the full ZIP and open **Site Audit.exe**. WinUI requires the x64 Windows App Runtime 1.8. The classic interface is available without the runtime.
- Choose an earlier scan as a baseline, filter new, worsened, fixed, unverified, or recurring findings, and run focused retests.
- Save daily or weekly scans to run through Windows Task Scheduler while the app is closed and you are signed in.
- The Windows launcher verifies signed updates and falls back to an earlier version if an update fails to start.

The Apple silicon build requires macOS 15 or later. Accessibility checks bundle [axe-core 4.12.1 source](https://github.com/dequelabs/axe-core/tree/v4.12.1) under the Mozilla Public License 2.0.
