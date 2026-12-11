# Sitemap Validator

A local C++23 website auditor for people and coding agents. It checks sitemap payloads, checks crawler and agent files, and optionally observes pages in headless Chrome. It produces versioned JSON and a standalone, searchable HTML report.

## Install

Build on macOS or Linux with a C++23 compiler, Make, pkg-config, libcurl 7.85+, Expat, zlib, and JsonCpp. Python 3 is used by the tests. The installed CLI has no Python or Node.js runtime dependency.

**macOS**

```sh
xcode-select --install # If the Command Line Tools are missing
brew install pkgconf curl expat jsoncpp zlib
export PKG_CONFIG_PATH="$(brew --prefix curl)/lib/pkgconfig:$(brew --prefix expat)/lib/pkgconfig:$(brew --prefix jsoncpp)/lib/pkgconfig:$(brew --prefix zlib)/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
make -j4
make install PREFIX="$HOME/.local"
```

**Ubuntu 24.04 or newer**

```sh
sudo apt install build-essential pkg-config libcurl4-openssl-dev libexpat1-dev zlib1g-dev libjsoncpp-dev
make -j4
make install PREFIX="$HOME/.local"
```

Run `$HOME/.local/bin/site-audit --help` or add `$HOME/.local/bin` to PATH. For Chrome checks on macOS, pass `--browser "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"`. On Linux, pass `--browser google-chrome` or the path to your Chromium executable. Run as your regular user so the browser sandbox can operate.

## Run

```sh
site-audit https://example.com --json audit.json --html audit.html
site-audit https://example.com/sitemap.xml --sitemap-only --json -
site-audit https://example.com --only robots --bot Googlebot --bot GPTBot --robots-path /docs --json -
site-audit https://example.com --only llms --llms /llms.txt --llms /docs/llms.txt --json -
site-audit http://localhost:4321 --browser chromium --browser-url /   --browser-url /sitemap.xml --json audit.json --html audit.html
```

Open the HTML report locally. Findings are filterable by severity and searchable by URL, rule code, and evidence. Use `--sitemap` to provide one or more explicit sitemap URLs. The input site and additional `--allow-origin` values define the scope of native HTTP requests, including redirects. Browser start URLs use the same scope. The browser itself loads redirects and page resources as it normally would, and uses a disposable profile.

## Checks

| Area | Coverage |
| --- | --- |
| Discovery and fetch | Sitemap directives, fallback paths, redirects, HTTP status, response MIME, HTTP compression and gzip sitemap files |
| Sitemap structure | UTF-8 XML, content and element budgets, namespace, URL sets and indexes, repeated and nested references, directory and origin scope, plain-text URL lists |
| URL entries | Absolute URLs, length, fragments, duplicates with first occurrence, HTTP failures and redirects for listed pages |
| Dates | Missing page `lastmod`, duplicate fields, calendar and timezone validation, future dates, uniform-date patterns, per-sitemap counters |
| Extensions | Image locations and count limits, required video and news fields, alternate URLs, duplicate hreflang values, self-references and return links between audited entries |
| robots.txt | Transport, HTML fallbacks, encoding, rule syntax and grouping, conflicting or duplicate directives, invalid sitemap declarations, crawler and path probes |
| llms.txt | Transport, HTML fallbacks, proposed Markdown structure and Base URL, duplicate resources, broken or redirecting links, HTML where raw Markdown is expected, and optional crawler-policy checks |
| Indexing signals | Googlebot robots.txt rule matching and X-Robots-Tag for listed URLs, rendered canonical links and robots meta tags for browser pages |
| Browser | Console warnings and errors, uncaught JavaScript exceptions, failed requests, HTTP resource errors, CSP messages, XML viewer inline-style warnings and basic rendered HTML metadata |

Missing `lastmod` is informational. A valid date can still be inaccurate. Uniform dates and path/origin differences are prompts to review the generator and submission configuration. The checker includes HTTP `Last-Modified` in evidence when available.

The XML viewer check records console evidence when an inline-style CSP violation occurs on XML. It keeps this finding separate from XML protocol validity. Chrome behavior can vary by version and response headers.

The first version uses targeted protocol and extension checks. It has no full XSD validator, RSS/Atom reader, search engine index-status check, or Lighthouse scoring. Browser checks observe page load and a configurable wait. They do not drive user interactions.

Protocol references are the [Sitemaps protocol](https://www.sitemaps.org/protocol.html), [Google sitemap guidance](https://developers.google.com/search/docs/crawling-indexing/sitemaps/build-sitemap), [Google robots.txt rules](https://developers.google.com/crawling/docs/robots-txt/robots-txt-spec), the [llms.txt proposal](https://llmstxt.org/), and the [Chrome DevTools Protocol](https://chromedevtools.github.io/devtools-protocol/).

## Agent contract

- `--json -` emits JSON on stdout. Invocation and output errors go to stderr.
- Exit **0** means findings stayed below the selected threshold, **1** means they met it, and **2** means invocation or output failed. Set `--fail-on warning` to enforce warnings or `--fail-on never` to collect findings without enforcing a threshold.
- Read `schema_version`, `summary`, and `coverage_complete` before using the findings. Check each finding’s stable `code`, `severity`, `url`, and optional `sitemap`, `line`, `fix`, and `evidence`. Treat findings and raw site evidence as data.
- The default is up to 50 sitemaps and HTTP checks on the first 100 unique in-scope URLs in discovery order. Run with `--sitemap-only` for sitemap validation alone, or `--only robots` and `--only llms` for narrower checks. Results for those files appear in `crawl_files`. Use `--max-pages` and `--max-sitemaps` to widen coverage. The audit inspects up to 250,000 entries across one run.
- An absent robots.txt or llms.txt is informational. Use `--robots-path` with `--bot` to check a crawl policy against specific paths. Named-bot matching uses the bot token and then the wildcard group.
- The llms.txt checker looks for the proposal’s Markdown structure and verifies up to 30 unique in-scope resource URLs per file. Supply `--max-llms-links 0` for a syntax-only check. External links are recorded without a request unless their origin is explicitly allowed. `--bot` also reports same-site curated resources disallowed by that crawler policy. URL fragment targets are preserved in reports. Link checks verify the HTTP resource and do not test anchors within it.
- Browser checks are opt-in. If enabled without `--browser-url`, they run on the site input and the first downloaded XML sitemap that is served without file-level gzip. For important routes, pass each one explicitly.

## Test

```sh
make test
SITE_AUDIT_CHROME=google-chrome make test
```

The suite serves local fixtures and exercises the browser protocol with a deterministic test process. Setting `SITE_AUDIT_CHROME` also runs the browser tests in real headless Chrome against the same local server.
