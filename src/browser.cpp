#include "journeys.hpp"
#include "experience.hpp"
#include "review.hpp"
#include "experiments.hpp"
#include "audit.hpp"
#include "retest.hpp"
#include "browser_scenarios.hpp"
#include "frontend_inspection.hpp"
#include "child_environment.hpp"

#include <utility>
#include <algorithm>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <future>
#include "win_process.hpp"
#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

#ifndef _WIN32
class Fd {
    int fd = -1;
public:
    explicit Fd(int value = -1) : fd(value) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd(other.fd) { other.fd = -1; }
    ~Fd() { reset(); }
    void reset() { if (fd >= 0) close(fd); fd = -1; }
    int get() const { return fd; }
};

std::pair<Fd, Fd> make_pipe() {
    int pipe_ends[2];
    if (pipe(pipe_ends) != 0) throw std::runtime_error("Cannot create Chromium pipe");
    Fd read_end(pipe_ends[0]), write_end(pipe_ends[1]);
    Fd read_high(fcntl(read_end.get(), F_DUPFD_CLOEXEC, 10));
    Fd write_high(fcntl(write_end.get(), F_DUPFD_CLOEXEC, 10));
    if (read_high.get() < 0 || write_high.get() < 0) throw std::runtime_error("Cannot reserve Chromium descriptors");
    return {std::move(read_high), std::move(write_high)};
}

#endif

class Profile {
public:
    std::filesystem::path path;
    Profile() {
#ifdef _WIN32
        path = win::temporary_directory(std::filesystem::temp_directory_path());
#else
        string pattern = (std::filesystem::temp_directory_path() / "site-audit-XXXXXX").string();
        if (!mkdtemp(pattern.data())) throw std::runtime_error("Cannot create disposable Chromium profile");
        path = pattern;
#endif
    }
    ~Profile() { std::error_code error; std::filesystem::remove_all(path, error); }
};

#ifndef _WIN32
struct Child {
    pid_t pid = -1;
    ~Child() {
        if (pid < 0) return;
        kill(-pid, SIGTERM);
        for (int attempts = 0; attempts < 25; ++attempts) {
            int status;
            auto got = waitpid(pid, &status, WNOHANG);
            if (got == pid || (got < 0 && errno != EINTR)) return;
            usleep(10000);
        }
        kill(-pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
};

bool ready(int fd, short events, Clock::time_point deadline) {
    for (;;) {
        auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (millis <= 0) return false;
        pollfd state{fd, events, 0};
        const auto count = poll(&state, 1, static_cast<int>(millis));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw std::runtime_error("Chromium pipe polling failed");
        return count != 0;
    }
}

#endif

class DevTools {
    Profile profile;
#ifdef _WIN32
    std::pair<win::Handle, win::Handle> inbound = win::pipe(false), outbound = win::pipe(true);
    win::Process child;
#else
    std::pair<Fd, Fd> inbound = make_pipe(), outbound = make_pipe();
    Child child;
#endif
    int id = 0;
    string buffer;
    size_t message_start = 0, searched = 0;
    Json::StreamWriterBuilder writer;
    std::unique_ptr<Json::CharReader> reader;

public:
    explicit DevTools(const string& executable) {
        Json::CharReaderBuilder builder;
        builder["collectComments"] = false;
        reader.reset(builder.newCharReader());
        writer["indentation"] = "";
#ifdef _WIN32
        auto handle_text = [](HANDLE handle) {
            return std::to_wstring(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(handle)));
        };
        std::vector<std::wstring> args{win::wide(executable), L"--headless", L"--no-first-run",
            L"--no-default-browser-check", L"--disable-background-networking", L"--disable-extensions",
            L"--enable-automation", L"--enable-logging=stderr", L"--remote-debugging-pipe",
            L"--remote-debugging-io-pipes=" + handle_text(outbound.first.get()) + L"," + handle_text(inbound.second.get()),
            L"--user-data-dir=" + profile.path.wstring(), L"about:blank"};
        auto nil = win::file(L"NUL", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
        auto log = win::file(profile.path / L"stderr.log", GENERIC_WRITE, CREATE_NEW);
        child = win::Process::launch(args, nil, nil, log, {outbound.first.get(), inbound.second.get()});
        close_peer();
#else
        std::vector<string> args{executable, "--headless", "--no-first-run", "--no-default-browser-check",
            "--disable-background-networking", "--disable-extensions", "--disable-dev-shm-usage",
            "--enable-automation", "--remote-debugging-pipe",
#ifdef __APPLE__
            // Branded builds can register or install an updater during an automated run.
            "--disable-updater-scheduler", "--disable-component-update", "--disable-default-apps", "--disable-sync",
#endif
            "--user-data-dir=" + profile.path.string(), "about:blank"};
        std::vector<char*> argv;
        for (auto& arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);

        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attrs;
        auto check = [](int status) {
            if (status != 0) throw std::runtime_error("Cannot set up or start Chromium (OS error " + std::to_string(status) + ")");
        };
        check(posix_spawn_file_actions_init(&actions));
        struct ActionsGuard {
            posix_spawn_file_actions_t& actions;
            ~ActionsGuard() { posix_spawn_file_actions_destroy(&actions); }
        } action_guard{actions};
        check(posix_spawnattr_init(&attrs));
        struct AttrGuard {
            posix_spawnattr_t& attrs;
            ~AttrGuard() { posix_spawnattr_destroy(&attrs); }
        } attr_guard{attrs};
        check(posix_spawn_file_actions_adddup2(&actions, outbound.first.get(), 3));
        check(posix_spawn_file_actions_adddup2(&actions, inbound.second.get(), 4));
        check(posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0));
        check(posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0));
        auto log = profile.path / "stderr.log";
        check(posix_spawn_file_actions_addopen(&actions, 2, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600));
        check(posix_spawnattr_setflags(&attrs, POSIX_SPAWN_SETPGROUP));
        check(posix_spawnattr_setpgroup(&attrs, 0));
        pid_t pid = -1;
        // Browser subprocesses need desktop and locale settings, not the
        // caller's CI credentials, shell hooks, proxy passwords or agent sockets.
        auto environment = child_environment();
        std::erase_if(environment, [](const char* entry) {
            if (!entry) return false;
            const std::string_view item(entry);
            const auto key = item.substr(0, item.find('='));
            static constexpr std::string_view allowed[] = {
                "PATH", "HOME", "USER", "LOGNAME", "TMPDIR", "LANG", "LC_ALL", "LC_CTYPE", "TZ",
                "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "XDG_RUNTIME_DIR", "XDG_DATA_DIRS",
                "__CF_USER_TEXT_ENCODING", "FONTCONFIG_PATH", "FONTCONFIG_FILE"
            };
            return std::ranges::find(allowed, key) == std::end(allowed);
        });
        check(posix_spawnp(&pid, executable.c_str(), &actions, &attrs, argv.data(), environment.data()));
        child.pid = pid;
        // Only the child should hold the peer ends.
        close_peer();
        if (fcntl(outbound.second.get(), F_SETFL, O_NONBLOCK) < 0) throw std::runtime_error("Cannot configure browser pipe");
#endif
    }

    void capture_startup_evidence(Value& evidence) const {
#ifdef _WIN32
        if (child.finished()) {
            try { evidence["process_exit_code"] = static_cast<Json::UInt64>(child.wait()); }
            catch (const std::exception&) {}
        }
#endif
        auto log = startup_log();
        if (!log.empty()) evidence["stderr_tail"] = std::move(log);
    }

    string startup_log() const {
        std::ifstream log(profile.path / "stderr.log", std::ios::binary | std::ios::ate);
        auto end = log.tellg();
        if (end <= 0) return {};
        auto length = std::min<std::streamoff>(end, 4096);
        string tail(static_cast<size_t>(length), '\0');
        log.seekg(-length, std::ios::end);
        log.read(tail.data(), length);
        tail.resize(static_cast<size_t>(log.gcount()));
        return tail;
    }

    int send(const string& method, Value params, const string& session, Clock::time_point deadline) {
        Value message;
        message["id"] = ++id;
        message["method"] = method;
        message["params"] = std::move(params);
        if (!session.empty()) message["sessionId"] = session;
        string data = Json::writeString(writer, message);
        data.push_back('\0');
#ifdef _WIN32
        if (Clock::now() >= deadline || data.size() > 32768) throw std::runtime_error("Chromium command exceeds its budget");
        DWORD written;
        if (!WriteFile(outbound.second.get(), data.data(), static_cast<DWORD>(data.size()), &written, nullptr) ||
            written != data.size()) win::fail("Cannot write Chromium command");
#else
        for (size_t offset = 0; offset < data.size();) {
            if (!ready(outbound.second.get(), POLLOUT, deadline)) throw std::runtime_error("Chromium command timed out");
            auto sent = write(outbound.second.get(), data.data() + offset, data.size() - offset);
            if (sent < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (sent <= 0) throw std::runtime_error("Chromium closed the command pipe");
            offset += static_cast<size_t>(sent);
        }
#endif
        return id;
    }

    std::optional<Value> receive(Clock::time_point deadline) {
        for (;;) {
            auto separator = buffer.find('\0', searched);
            if (separator != string::npos) {
                Value message;
                string errors;
                if (!reader->parse(buffer.data() + message_start, buffer.data() + separator, &message, &errors))
                    throw std::runtime_error("Invalid DevTools protocol response");
                message_start = searched = separator + 1;
                return message;
            }
            // Compact only when more bytes are needed. Never search an
            // incomplete frame twice, including after a deadline expires.
            if (message_start) {
                buffer.erase(0, message_start);
                message_start = 0;
            }
            searched = buffer.size();
            char chunk[8192];
#ifdef _WIN32
            DWORD available = 0;
            if (Clock::now() >= deadline) return std::nullopt;
            if (!PeekNamedPipe(inbound.first.get(), nullptr, 0, nullptr, &available, nullptr))
                win::fail("Chromium closed the response pipe");
            if (!available) {
                std::this_thread::sleep_for(8ms);
                continue;
            }
            DWORD count = 0;
            if (!ReadFile(inbound.first.get(), chunk, std::min<DWORD>(sizeof(chunk), available), &count, nullptr) || !count)
                win::fail("Cannot read Chromium response");
#else
            if (!ready(inbound.first.get(), POLLIN, deadline)) return std::nullopt;
            auto count = read(inbound.first.get(), chunk, sizeof(chunk));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("Chromium exited before completing the audit");
#endif
            buffer.append(chunk, static_cast<size_t>(count));
            if (buffer.size() > 8 * 1024 * 1024) throw std::runtime_error("DevTools message exceeded 8 MiB");
        }
    }

    Value command(const string& method, Value params, const string& session, Clock::time_point deadline,
                  auto&& handle_event) {
        int wanted = send(method, std::move(params), session, deadline);
        while (auto message = receive(deadline)) {
            if ((*message)["id"].asInt() == wanted) {
                if (message->isMember("error")) throw std::runtime_error(method + ": " + (*message)["error"]["message"].asString());
                return std::move((*message)["result"]);
            }
            handle_event(*message);
        }
        throw std::runtime_error(method + " timed out");
    }

private:
    void close_peer() {
        inbound.second.reset();
        outbound.first.reset();
    }
};

constexpr auto inspection = R"JS((() => {
  const d = document;
  const html = d.contentType === 'text/html' || d.contentType === 'application/xhtml+xml';
  const canonical = [...d.querySelectorAll('head link[rel]')]
    .filter(x => x.rel.toLowerCase().split(/\s+/).includes('canonical')).map(x => x.getAttribute('href') ? x.href : '');
  const robots = [...d.querySelectorAll('head meta[name]')]
    .filter(x => ['robots','googlebot'].includes(x.name.toLowerCase())).map(x => x.content);
  let text = {};
  if (html && d.body) {
    const rendered = el => el.getClientRects().length &&
      getComputedStyle(el).visibility === 'visible' && !el.closest('[hidden]');
    const main = [...d.querySelectorAll('main,[role="main"]')].find(rendered) ||
      [...d.querySelectorAll('article')].find(rendered) || d.body;
    const visible = (main.innerText || '').trim();
    const body = (d.body.innerText || '').trim();
    const skipped = 'SCRIPT STYLE TEMPLATE NOSCRIPT SVG CANVAS'.split(' ');
    const blocks = new Set('ADDRESS ARTICLE ASIDE BLOCKQUOTE BR CAPTION DD DETAILS DIV DL DT FIELDSET FIGCAPTION FIGURE FOOTER FORM H1 H2 H3 H4 H5 H6 HEADER HR LI MAIN NAV OL P PRE SECTION SUMMARY TABLE TBODY TD TH TR UL'.split(' '));
    let dom = '', domLimited = false;
    const walk = node => {
      if (domLimited) return;
      if (node.nodeType === Node.TEXT_NODE) {
        const remaining = 8192 - dom.length;
        domLimited = node.data.length > remaining;
        dom += node.data.slice(0, remaining);
      } else if (node.nodeType === Node.ELEMENT_NODE && !skipped.includes(node.tagName.toUpperCase())) {
        const block = blocks.has(node.tagName.toUpperCase());
        const boundary = () => { if (dom && !/\s$/.test(dom)) {
          if (dom.length < 8192) dom += ' ';
        }};
        if (block) boundary();
        for (const child of node.childNodes) {
          walk(child);
          if (domLimited) break;
        }
        if (block) boundary();
      }
    };
    walk(main);
    const head = value => value.slice(0,8192).replace(/[\uD800-\uDBFF]$/u,'');
    text = {visible:head(visible), body:head(body), dom:head(dom.trim()),
      scope:main === d.body ? 'body' : main.matches('article') ? 'article' : 'main content',
      visible_limited:visible.length > 8192, body_limited:body.length > 8192, dom_limited:domLimited,
      limited:visible.length > 8192 || body.length > 8192 || domLimited,
      words:(visible.match(/\S+/g)||[]).length};
  }
  const anchors = html ? d.querySelectorAll('a[href]') : [];
  const crawlerLinks = new Set();
  for (let i=0; i<Math.min(anchors.length,512) && crawlerLinks.size<=256; ++i) {
    const href = anchors[i].href;
    if (href && href.length <= 2048) crawlerLinks.add(href);
  }
  return {url: location.href, content_type: d.contentType, html, title: d.title,
    crawler_text:text,
    crawler_links:[...crawlerLinks].slice(0,256),
    crawler_links_limited:anchors.length > 512 || crawlerLinks.size > 256,
    canonical, robots, h1: d.querySelectorAll('h1').length, language: d.documentElement?.lang || '',
    description_text: d.querySelector('head meta[name="description" i]')?.content.trim().slice(0,2048)||'',
    description: [...d.querySelectorAll('head meta[name]')].some(x => x.name.toLowerCase() === 'description' && x.content.trim())};
})())JS";

constexpr auto quality_observer = R"JS((() => {
  if (globalThis.__siteAuditVitals) return;
  const state = globalThis.__siteAuditVitals = { lcp_ms: null, cls: null, blocking_ms: null, observers: [] };
  let first = 0, last = 0, session = 0;
  const observe = (type, record) => {
    if (!PerformanceObserver.supportedEntryTypes.includes(type)) return false;
    const observer = new PerformanceObserver(list => list.getEntries().forEach(record));
    observer.observe({type, buffered: true});
    state.observers.push([observer, record]);
    return true;
  };
  state.frames=[];
  observe('long-animation-frame',e=>{if(state.frames.length<30)state.frames.push(e)});
  observe('largest-contentful-paint', e => {
    state.lcp_ms = e.startTime;
    state.lcp_url = e.url;
  });
  if (observe('layout-shift', e => {
    if (e.hadRecentInput) return;
    state.shifts??=[];
    if(state.shifts.length<20)state.shifts.push({time:Math.round(e.startTime),score:e.value,
      sources:(e.sources||[]).slice(0,4).map(s=>({element:s.node?.localName||'unknown',id:s.node?.id?.slice(0,64),
      dx:Math.round(s.currentRect.x-s.previousRect.x),dy:Math.round(s.currentRect.y-s.previousRect.y)}))});
    if (!session || e.startTime - last >= 1000 || e.startTime - first >= 5000) {
      session = 0;
      first = e.startTime;
    }
    last = e.startTime;
    session += e.value;
    state.cls = Math.max(state.cls, session);
  })) state.cls = 0;
  if (observe('longtask', e => state.blocking_ms += Math.max(0, e.duration - 50))) state.blocking_ms = 0;
})())JS";

constexpr auto performance_snapshot = R"JS((() => {
  const paint = globalThis.__siteAuditVitals?.lcp_url;
  const items = new Map();
  for (const entry of performance.getEntriesByType('resource').slice(0, 4000)) {
    if (entry.name.length > 4096 || !/^https?:/.test(entry.name)) continue;
    if (entry.renderBlockingStatus !== 'blocking' || entry.duration < 100) continue;
    const previous = items.get(entry.name);
    if (!previous || previous.blocking_ms < entry.duration)
      items.set(entry.name, {blocking_ms: Math.round(entry.duration)});
  }
  for (let i = 0; i < Math.min(document.images.length, 1500); ++i) {
    const img = document.images[i];
    const url = img.currentSrc.split('#')[0];
    if (!/^https?:/.test(url) || url.length > 4096) continue;
    const item = items.get(url) || {};
    const rect = img.getBoundingClientRect();
    if (url === paint && img.loading === 'lazy') item.lazy_lcp = true;
    if (img.complete && img.naturalWidth && rect.width && rect.height && !img.srcset &&
        !img.closest('picture') && getComputedStyle(img).objectFit !== 'none') {
      const ratio = Math.min(img.naturalWidth / rect.width, img.naturalHeight / rect.height) /
          Math.max(1, devicePixelRatio);
      if (!item.ratio || ratio < item.ratio) {
        item.ratio = ratio;
        item.intrinsic = img.naturalWidth + ' × ' + img.naturalHeight;
        item.display = Math.ceil(rect.width * devicePixelRatio) + ' × ' + Math.ceil(rect.height * devicePixelRatio);
      }
    } else item.uncertain = true;
    items.set(url, item);
  }
  return [...items].filter(([,v]) => v.lazy_lcp || v.blocking_ms || (v.ratio >= 2 && !v.uncertain))
      .slice(0, 500).map(([url, data]) => ({url, ...data}));
})())JS";

constexpr auto quality_snapshot = R"JS((() => {
  const state = globalThis.__siteAuditVitals;
  if (state) for (const [observer, record] of state.observers) observer.takeRecords().forEach(record);
  const nav = performance.getEntriesByType('navigation')[0];
  // Ambiguous resource matches cannot reliably identify the painted request.
  const matches = state?.lcp_url ? performance.getEntriesByName(state.lcp_url, 'resource')
    .filter(r => r.responseEnd > 0 && r.responseEnd <= state.lcp_ms) : [];
  const asset = matches.length === 1 ? matches[0] : null;
  return {lcp_start: asset?.startTime, lcp_end: asset?.responseEnd, lcp_ms: state?.lcp_ms ?? null, cls: state?.cls ?? null, blocking_ms: state?.blocking_ms ?? null,
    ttfb_ms: nav ? nav.responseStart - nav.startTime : null,
    lcp_url: state?.lcp_url || '', page_origin: location.origin, page_url: location.href, language: document.documentElement.lang,
    text: (document.body?.innerText || '').slice(0, 180000)};
})())JS";

// Read decoded pixels only. Never fetch extra URLs or retain the original file.
constexpr auto image_previews = R"JS((() => {
  const canvas = document.createElement('canvas');
  const context = canvas.getContext('2d');
  if (!context) return [];
  const seen = new Set(), previews = [];
  let budget = 384 * 1024;
  for (const img of document.images) {
    if (seen.size >= 160 || budget < 512) break;
    const url = img.currentSrc.split('#')[0];
    if (!img.complete || !img.naturalWidth || !img.naturalHeight || !/^https?:/.test(url) ||
        url.length > 4096 || seen.has(url) || img.naturalWidth * img.naturalHeight > 16000000) continue;
    seen.add(url);
    try {
      const scale = Math.min(1, 144 / Math.max(img.naturalWidth, img.naturalHeight));
      canvas.width = Math.max(1, Math.round(img.naturalWidth * scale));
      canvas.height = Math.max(1, Math.round(img.naturalHeight * scale));
      context.drawImage(img, 0, 0, canvas.width, canvas.height);
      const data = canvas.toDataURL('image/webp', 0.72);
      if (!data.startsWith('data:image/webp;base64,') || data.length > Math.min(32768, budget)) continue;
      previews.push({url, data: data.slice(data.indexOf(',') + 1)});
      budget -= data.length;
    } catch { /* Cross-origin pixels may be unavailable. */ }
  }
  return previews;
})())JS";

constexpr auto axe_audit = R"JS((async () => {
  const focusedRule = globalThis.__siteAuditFocusedAxe;
  const settings = {elementRef:true};
  if (focusedRule) settings.runOnly = {type:'rule',values:[focusedRule]};
  const result = await axe.run(document, settings);
  const visible = node => {
    const el = node.element;
    if (!el || el.closest('[hidden],[inert],[aria-hidden=true],:disabled') ||
        !el.checkVisibility({opacityProperty:true,visibilityProperty:true})) return false;
    for (const r of el.getClientRects()) {
      const x=(Math.max(0,r.left)+Math.min(innerWidth,r.right))/2;
      const y=(Math.max(0,r.top)+Math.min(innerHeight,r.bottom))/2;
      if (r.right<=0 || r.bottom<=0 || r.left>=innerWidth || r.top>=innerHeight) continue;
      const hit = document.elementFromPoint(x,y);
      if (hit && el.contains(hit)) return true;
    }
    return false;
  };
  for (const list of [result.violations,result.incomplete])
    for (const rule of list) if (rule.id==='color-contrast') rule.nodes=rule.nodes.filter(visible);
  const summarize = items => items.filter(rule=>rule.nodes.length).map(rule => ({
    id: rule.id, impact: rule.impact, description: rule.description,
    help: rule.help, help_url: rule.helpUrl, tags: rule.tags, count: rule.nodes.length,
    nodes: rule.nodes.slice(0, 12).map(node => ({
      selector: node.target, explanation: node.failureSummary, html: node.html.slice(0, 700)
    }))
  }));
  return {version: result.testEngine.version, violations: summarize(result.violations),
    incomplete: summarize(result.incomplete), passes: result.passes.length,
    inapplicable: result.inapplicable.length};
})())JS";

string field(const Value& object, const char* key) {
    return object[key].isString() ? object[key].asString() : string();
}

class PageAudit {
    const Url& url;
    Report& report;
    const std::set<string>& origins;
    string scenario;
    Value transport;
    struct Transfer {
        string address, initiator;
        bool browser_cache = false, service_worker = false, sets_cookie = false;
        int status = 0, wire_status = 0;
        std::optional<Json::UInt64> bytes;
    };
    std::map<string, Transfer> transfers;
    std::map<string, string> stylesheet_urls;
    std::map<string, unsigned> sheet_lengths;
    std::map<string, std::set<string>> variants;
    Value bfcache_reasons;
    string document_request;
    Value cdn{Json::objectValue};
    std::set<string> endpoints;
    string blocked_api;
    bool intercepted = false;
    unsigned paint_count=0;
    double painted_area=0;
    bool warm = false;
    std::set<std::pair<string, string>> seen;
    std::map<string, string> requests;
    unsigned emitted = 0;
    bool limited = false, started = false;
    bool xml = false, inline_csp = false, document_success = false;
    string frame_id;
    bool inspect_quality = false;
    std::map<string, Value> quality_assets;

public:
    PageAudit(const Url& url, Report& report, const std::set<string>& origins) : url(url), report(report), origins(origins) {}
    void finding(string severity, string code, string message, Value evidence = Value(Json::objectValue)) {
        if (message.size() > 2000) {
            message.resize(2000);
            message += " [truncated]";
        }
        if (!scenario.empty() && evidence.isObject()) evidence["scenario"] = scenario;
        const auto key = std::make_pair(code, message);
        if (seen.contains(key)) return;
        if (emitted == 200) {
            if (!limited) report.add("warning", "browser.event_budget", url.absolute, "Browser finding limit reached.");
            limited = true;
            report.complete = false;
            return;
        }
        seen.insert(key);
        ++emitted;
        report.add(severity, code, url.absolute, message, {}, 0, {}, evidence);
    }

    void event(const Value& event) {
        auto name = field(event, "method");
        const auto& params = event["params"];
        if (name == "CSS.styleSheetAdded" && stylesheet_urls.size() < 1500) {
            const auto& header = params["header"];
            stylesheet_urls[field(header, "styleSheetId")] = field(header, "sourceURL");
            if (header["length"].isUInt()) sheet_lengths[field(header,"sourceURL")]=header["length"].asUInt();
        }
        if (name=="LayerTree.layerPainted") {
            ++paint_count;
            painted_area+=params["clip"]["width"].asDouble()*params["clip"]["height"].asDouble();
        }
        if (!started) return;
        if (!blocked_api.empty()) return;
        const auto request_id = field(params, "requestId");
        auto transfer = transfers.find(request_id);
        if (name == "Page.backForwardCacheNotUsed") {
            bfcache_reasons = params["notRestoredExplanations"];
        } else if (name == "Network.requestServedFromCache" && transfer != transfers.end()) {
            transfer->second.browser_cache = true;
        } else if (name == "Network.responseReceivedExtraInfo" && transfer != transfers.end()) {
            if (params["headers"].isObject())
                for (const auto& key : params["headers"].getMemberNames())
                    if (lower(key)=="set-cookie") transfer->second.sets_cookie=true;
            transfer->second.wire_status = params["statusCode"].asInt();
        } else if (name == "Network.loadingFinished" && transfer != transfers.end()) {
            const auto& bytes = params["encodedDataLength"];
            if (bytes.isNumeric() && bytes.asDouble() >= 0 && bytes.asDouble() < 1e15)
                transfer->second.bytes = static_cast<Json::UInt64>(bytes.asDouble());
        } else if (name == "Network.requestWillBeSent") {
            const auto address = field(params["request"], "url");
            if (inspect_quality && endpoints.size()<12 && (params["type"]=="XHR" || params["type"]=="Fetch") &&
                field(params["request"],"method")=="GET" && address.starts_with(url.origin+"/")) endpoints.insert(address);
            if (requests.size() < 10'000) requests[request_id] = address;
            if ((inspect_quality || warm) && !request_id.empty() && transfers.size() < 4000) {
                auto& row = transfers[request_id];
                row = {};
                row.address = address;
                const auto& initiator=params["initiator"];
                row.initiator=field(initiator,"url");
                if (row.initiator.empty() && initiator["stack"]["callFrames"].isArray() && !initiator["stack"]["callFrames"].empty())
                    row.initiator=field(initiator["stack"]["callFrames"][0],"url");
            }
        } else if (name == "Network.loadingFailed" && !params["canceled"].asBool()) {
            auto url = requests.find(field(params, "requestId"));
            if (url == requests.end()) return;
            Value evidence;
            evidence["resource_url"] = url->second;
            evidence["blocked_reason"] = field(params, "blockedReason");
            finding("warning", "browser.request_failed", field(params, "errorText") + " " + url->second, evidence);
        } else if (name == "Network.responseReceived") {
            const auto& response = params["response"];
            const int status = response["status"].asInt();
            if (transfer != transfers.end()) {
                auto& row = transfer->second;
                row.status = status;
                row.browser_cache = row.browser_cache || response["fromDiskCache"].asBool() ||
                                    response["fromPrefetchCache"].asBool();
                row.service_worker = response["fromServiceWorker"].asBool();
            }
            if (inspect_quality && params["type"]=="Document" && field(params,"frameId")==frame_id) {
                document_request=request_id;
                transport=Value(Json::objectValue);
                transport["http_protocol"]=field(response,"protocol");
                const auto& security=response["securityDetails"];
                if (security.isObject() && security["validTo"].isNumeric()) {
                    transport["tls"]=field(security,"protocol");
                    const auto now=std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
                    const auto days=(security["validTo"].asDouble()-double(now))/86400;
                    if (days>=0 && days<100000) transport["certificate_days_remaining"]=static_cast<int>(days);
                }
            }
            if (started && blocked_api.empty() && status==200 && (field(response,"url").starts_with("https://") || field(response,"url").starts_with("http://")) && !response["fromDiskCache"].asBool() &&
                !response["fromServiceWorker"].asBool() && cdn.size()<2000) {
                const auto address=field(response,"url");
                string cache,age,vary;
                const auto& headers=response["headers"];
                if (headers.isObject()) for (const auto& name:headers.getMemberNames()) {
                    auto key=lower(name);
                    if (key=="cf-cache-status" || (key=="x-cache" && cache.empty())) cache=lower(field(headers,name.c_str()));
                    if (key=="age") age=field(headers,name.c_str());
                    if (key=="vary") vary=field(headers,name.c_str());
                }
                if (!cache.empty() || !age.empty()) {
                    auto& row=cdn[address.substr(0,address.find('?'))];
                    const char* key=cache.starts_with("hit") || cache.starts_with("tcp_hit") ? "hits" :
                        cache.starts_with("miss") || cache.starts_with("tcp_miss") ? "misses" : "unknown";
                    row[key]=row[key].asUInt()+1;
                    if (!age.empty()) row["age"]=age.substr(0,24);
                    if (!vary.empty()) row["vary"]=vary.substr(0,200);
                    if (address.contains('?')) row["query"]=true;
                    auto& keys=variants[address.substr(0,address.find('?'))];
                    if (keys.size()<32) keys.insert(address);
                    row["variants"]=static_cast<unsigned>(keys.size());
                }
            }
            if (inspect_quality && status >= 200 && status < 300 && quality_assets.size() < 1500) {
                const auto type = field(params, "type");
                if (type == "Script" || type == "Stylesheet" || type == "Font" || type == "Image" || type == "Media") {
                    const auto address = field(response, "url");
                    if (address.starts_with("https://") || address.starts_with("http://")) {
                        Value asset;
                        asset["url"] = address;
                        asset["type"] = type;
                        asset["headers"] = Value(Json::objectValue);
                        const auto& headers = response["headers"];
                        for (const auto& name : headers.getMemberNames()) {
                            const auto key = lower(name);
                            if (key == "cache-control" || key == "age" || key == "expires" || key == "date" ||
                                key == "etag" || key == "last-modified" || key == "vary" ||
                                key == "content-encoding" || key == "content-type" || key == "cf-cache-status" || key == "x-cache" || key == "cache-status")
                                asset["headers"][key] = headers[name];
                        }
                        quality_assets.insert_or_assign(address, std::move(asset));
                    }
                }
            }
            if (status >= 400) {
                Value evidence;
                evidence["resource_url"] = field(response, "url");
                evidence["status"] = status;
                if (status>=500 && response["headers"].isObject()) {
                    Value headers(Json::objectValue);
                    for (const auto& name:response["headers"].getMemberNames())
                        if (response["headers"][name].isString()) headers[lower(name)]=response["headers"][name];
                    if (const auto ttl=error_cache_lifetime(headers);ttl && *ttl>300) {
                        evidence["freshness_seconds"]=*ttl;
                        report.add("warning","cache.error_lifetime",url.absolute,"A server error declares more than five minutes of freshness.",{},0,
                            "Separate transient error caching from successful responses. Review browser and CDN error TTLs.",evidence);
                    }
                }
                finding("warning", "browser.http_error", "HTTP " + std::to_string(status) + " " + field(response, "url"), evidence);
            }
            if (field(params, "type") == "Document" && (frame_id.empty() || field(params, "frameId") == frame_id)) {
                auto mime = lower(field(response, "mimeType"));
                xml = mime == "application/xml" || mime == "text/xml";
                document_success = status >= 200 && status < 300;
            }
        } else if (name == "Runtime.exceptionThrown") {
            const auto& details = params["exceptionDetails"];
            auto description = field(details["exception"], "description");
            Value evidence;
            evidence["source_url"] = field(details, "url");
            evidence["line"] = details["lineNumber"].asUInt() + 1;
            finding("error", "browser.exception", description.empty() ? field(details, "text") : description, evidence);
        } else if (name == "Runtime.consoleAPICalled") {
            auto type = field(params, "type");
            if (type != "error" && type != "warning" && type != "assert") return;
            string message;
            for (const auto& arg : params["args"]) {
                if (!message.empty()) message += ' ';
                const auto& value = arg["value"];
                if (value.isConvertibleTo(Json::stringValue) && !value.isNull()) message += value.asString();
                else message += field(arg, "description");
            }
            const auto normalized = lower(message);
            if (normalized.find("hydration failed") != string::npos || normalized.find("hydration mismatch") != string::npos ||
                normalized.find("text content did not match") != string::npos)
                finding("error", "browser.hydration_mismatch", message);
            else
                finding(type == "warning" ? "warning" : "error", "browser.console_" + type, message);
        } else if (name == "Log.entryAdded") {
            const auto& entry = params["entry"];
            auto level = field(entry, "level");
            auto source = field(entry, "source");
            auto message = field(entry, "text");
            if (level != "warning" && level != "error") return;
            auto normalized = lower(message);
            bool csp = source == "security" && (normalized.find("content security policy") != string::npos ||
                                                normalized.find("content-security-policy") != string::npos);
            if (csp && normalized.find("inline") != string::npos && normalized.find("style") != string::npos) inline_csp = true;
            Value evidence;
            evidence["source"] = source;
            evidence["source_url"] = field(entry, "url");
            finding(csp && !normalized.contains("report-only") ? "error" : "warning", csp ? "browser.csp" : "browser.log", message, evidence);
        }
    }

    Value scan(DevTools& cdp, const string& session, const Options& options, const string& axe_source, const Value& trial = Value()) {
        const bool testing=trial.isObject();
        const auto kind=testing?field(trial,"kind"):string{};
        bool blocked=false;
        Value deferred,held_search;
        bool search_active=false;
        Clock::time_point resume=Clock::time_point::max();
        inspect_quality = options.quality && !testing;
        auto deadline = Clock::now() + std::chrono::seconds(options.timeout);
        // Events can precede the Page.navigate response. Keep only the
        // bounded set seen during this navigation and match both IDs.
        std::set<std::pair<string,string>> loads;
        auto handle = [&](const Value& message) {
            if (field(message, "sessionId") != session) return;
            if (message["method"] == "Page.lifecycleEvent" && message["params"]["name"] == "load") {
                if (loads.size() < 512)
                    loads.emplace(field(message["params"],"frameId"), field(message["params"],"loaderId"));
                return;
            }
            if (field(message, "method") == "Fetch.requestPaused") {
                const auto& params = message["params"];
                const auto address = field(params["request"], "url");
                if (testing && field(params,"resourceType")=="Script") {
                    Value reply; reply["requestId"]=params["requestId"];
                    if (kind=="delay" && !blocked && address==field(trial,"target")) {
                        deferred=reply;
                        blocked=true;
                        resume=Clock::now()+std::chrono::seconds(5);
                        return;
                    }
                    const bool deny=(kind=="script" && address==field(trial,"target")) ||
                        (kind=="analytics" && std::ranges::any_of(trial["targets"],[&](const Value& t){return t==address;}));
                    if (deny) {blocked=true;reply["errorReason"]="BlockedByClient";}
                    cdp.send(deny?"Fetch.failRequest":"Fetch.continueRequest",reply,session,deadline);
                    return;
                }
                if (field(params,"resourceType")=="Fetch" || field(params,"resourceType")=="XHR") {
                    Value reply; reply["requestId"]=params["requestId"];
                    if (search_active && held_search.isNull() && field(params["request"],"method")=="GET" &&
                        address.starts_with(url.origin+"/") && address.contains('?')) {
                        const auto query=address.substr(address.find('?'))+"&";
                        if (query.contains("=audit&")) {
                            held_search=reply;
                            return;
                        }
                    }
                    const bool block=!blocked_api.empty() && address==blocked_api && field(params["request"],"method")=="GET";
                    if (block) { intercepted=true; reply["errorReason"]="Failed"; }
                    cdp.send(block?"Fetch.failRequest":"Fetch.continueRequest",reply,session,deadline);
                    return;
                }
                const auto destination = parse_url(address);
                const auto frame = field(params, "frameId");
                const bool main_document = (frame_id.empty() || frame == frame_id) && address != "about:blank";
                const bool allowed = address == "about:blank" ||
                    (destination && (!main_document || origins.contains(destination->origin))) ||
                    (!main_document && (address.starts_with("data:") || address.starts_with("blob:") ||
                                         address == "about:srcdoc"));
                Value reply;
                reply["requestId"] = params["requestId"];
                if (!allowed) {
                    reply["errorReason"] = "BlockedByClient";
                    Value evidence;
                    evidence["destination"] = address;
                    finding("error", "browser.out_of_scope_navigation", "Browser navigation left the allowed site scope.", evidence);
                }
                cdp.send(allowed ? "Fetch.continueRequest" : "Fetch.failRequest", reply, session, deadline);
            } else {
                event(message);
            }
        };
        auto call = [&](const string& method, Value params = Value(Json::objectValue)) {
            return cdp.command(method, std::move(params), session, deadline, handle);
        };
        for (const auto* domain : {"Page.enable", "Runtime.enable", "Log.enable", "Network.enable"}) call(domain);
        frame_id = field(call("Page.getFrameTree")["frameTree"]["frame"], "id");
        Value interception;
        interception["patterns"][0]["resourceType"] = "Document";
        if (testing) interception["patterns"][1]["resourceType"]="Script";
        call("Fetch.enable", interception);
        auto add_script = [&](const char* source) {
            Value observer;
            observer["source"] = source;
            observer["worldName"] = "SiteAuditQuality";
            call("Page.addScriptToEvaluateOnNewDocument", observer);
        };
        auto set_cache = [&](bool cold) {
            Value cache;
            cache["cacheDisabled"] = cold;
            call("Network.setCacheDisabled", cache);
            Value worker;
            worker["bypass"] = cold;
            call("Network.setBypassServiceWorker", worker);
        };
        auto wait_events = [&](unsigned milliseconds) {
            auto stop = std::min(deadline, Clock::now() + std::chrono::milliseconds(milliseconds));
            while (Clock::now() < stop) {
                auto message = cdp.receive(stop);
                if (!message) break;
                handle(*message);
            }
        };
        Value lifecycle;
        lifecycle["enabled"] = true;
        call("Page.setLifecycleEventsEnabled", lifecycle);
        auto navigate = [&](const string& address) {
            if (options.focused_retest) document_success=false;
            loads.clear();
            Value input;
            input["url"] = address;
            auto nav = call("Page.navigate", input);
            if (nav.isMember("errorText")) throw std::runtime_error(nav["errorText"].asString());
            if (!nav.isMember("loaderId")) return nav; // Same-document navigation.
            const auto expected = std::pair{field(nav,"frameId"),field(nav,"loaderId")};
            while (!loads.contains(expected)) {
                if (resume<=Clock::now()) {
                    cdp.send("Fetch.continueRequest",deferred,session,deadline);
                    resume=Clock::time_point::max();
                }
                auto message = cdp.receive(std::min(deadline,resume));
                if (!message && resume<deadline) continue;
                if (!message) throw std::runtime_error("The browser did not receive the page load event within the " + std::to_string(options.timeout) + " second timeout.");
                handle(*message);
            }
            return nav;
        };
        if (options.quality) {
            add_script(quality_observer);
            set_cache(false);
        }
        const bool journey=kind=="journey" || kind=="reject" || kind=="accept";
        if (journey) {
            Json::StreamWriterBuilder writer;
            writer["indentation"]="";
            const auto code=string(journeys::boot)+"("+Json::writeString(writer,Value(url.absolute))+","+
                Json::writeString(writer,Value(kind))+")";
            add_script(code.c_str());
        }
        if (testing && !journey && kind!="analytics" && kind!="control" && kind!="script" && kind!="delay") {
            Json::StreamWriterBuilder writer;
            writer["indentation"]="";
            const auto code=string(experiments::install)+"("+Json::writeString(writer,Value(kind))+","+
                Json::writeString(writer,trial["target"])+")";
            add_script(code.c_str());
        }
        if (options.deep && !testing) {
            add_script(scenarios::boot);
            add_script(review::boot);
            for (const auto* command : {"DOM.enable", "CSS.enable", "Profiler.enable", "CSS.startRuleUsageTracking"})
                call(command);
            Value coverage;
            coverage["detailed"] = true;
            call("Profiler.startPreciseCoverage", coverage);
        }
        started = true;
        auto nav = navigate(url.absolute);
        wait_events(options.browser_wait);
        auto thumbnail=[&] {
            Value input;
            input["format"]="jpeg";input["quality"]=50;
            const auto data=field(call("Page.captureScreenshot",input),"data");
            return data.size()<=180000?data:string{};
        };
        if (testing) {
            wait_events(350);
            Value world,input;
            world["frameId"]=frame_id;world["worldName"]="SiteAuditQuality";
            input["contextId"]=call("Page.createIsolatedWorld",world)["executionContextId"];
            input["returnByValue"]=true;
            if (journey) {
                deadline=Clock::now()+std::chrono::seconds(std::max(options.timeout,30u));
                input["awaitPromise"]=true;
                if (kind=="journey") {
                    Value rules=interception;
                    rules["patterns"][2]["resourceType"]="Fetch";
                    rules["patterns"][3]["resourceType"]="XHR";
                    call("Fetch.enable",rules);
                    search_active=true;
                }
                input["expression"]="globalThis.runJourney?.()";
                auto result=call("Runtime.evaluate",input)["result"]["value"];
                if (!result.isObject()) throw std::runtime_error("Journey unavailable");
                if (result.isMember("search_pending") && result["search_pending"].asBool()) {
                    result.removeMember("search_pending");
                    wait_events(650);
                    search_active=false;
                    if (held_search.isObject()) cdp.send("Fetch.continueRequest",held_search,session,deadline);
                    input["expression"]="globalThis.finishSearch()";
                    result["search"]=call("Runtime.evaluate",input)["result"]["value"];
                    if (!result["search"].isObject()) throw std::runtime_error("Search probe interrupted");
                    result["search"]["earlier_request_held"]=held_search.isObject();
                }
                if (kind!="journey" && result["dismissed"].asBool()) {
                    navigate("about:blank");navigate(url.absolute);wait_events(options.browser_wait);
                    world["frameId"]=call("Page.getFrameTree")["frameTree"]["frame"]["id"];
                    input["contextId"]=call("Page.createIsolatedWorld",world)["executionContextId"];
                    input["expression"]="!!document.querySelector('button[data-site-audit-"+kind+"]')?.getClientRects().length";
                    result["banner_returned"]=call("Runtime.evaluate",input)["result"]["value"];
                }
                return result;
            }
            input["expression"]=quality_snapshot;
            const auto sample=call("Runtime.evaluate",input)["result"]["value"];
            input["expression"]=experiments::health;
            auto health=call("Runtime.evaluate",input)["result"]["value"];
            if (!health.isObject() || !sample.isObject()) throw std::runtime_error("Trial unavailable");
            for (auto key:{"lcp_ms","ttfb_ms","blocking_ms","cls"}) health[key]=sample[key];
            if (kind=="font_hint") {
                Json::StreamWriterBuilder writer;
                input["expression"]="performance.getEntriesByName("+Json::writeString(writer,trial["target"])+").some(e=>e.initiatorType==='link')";
                if (call("Runtime.evaluate",input)["result"]["value"].asBool()) health["applied"]=false;
            }
            if (kind=="script" || kind=="analytics" || kind=="delay") health["applied"]=blocked && resume==Clock::time_point::max();
            health["errors"]=static_cast<unsigned>(std::ranges::count_if(report.findings,[](const auto& issue){
                return issue.severity=="error" && issue.code!="browser.request_failed";
            }));
            if (trial["capture"].asBool()) health["screen_jpeg"]=thumbnail();
            return health;
        }
        Value evaluation;
        evaluation["expression"] = inspection;
        evaluation["returnByValue"] = true;
        auto state = call("Runtime.evaluate", evaluation);
        if (state.isMember("exceptionDetails") || !state["result"]["value"].isObject())
            throw std::runtime_error("Browser DOM inspection did not return a result");
        auto& metadata = state["result"]["value"];
        if (options.focused_retest || !document_success || limited) {
            metadata.removeMember("crawler_text");
            metadata.removeMember("crawler_links");
            metadata.removeMember("crawler_links_limited");
        }
        const auto& crawler_text = static_cast<const Value&>(metadata)["crawler_text"];
        if (crawler_text.isMember("words") && !crawler_text["visible_limited"].asBool() && crawler_text["words"].asUInt() >= 20)
            metadata["main_content_fingerprint"] = body_fingerprint(crawler_text["visible"].asString());
        if (inline_csp && xml) {
            finding("warning", "browser.xml_viewer_csp",
                    "An inline-style CSP violation occurred while displaying XML. Chromium’s built-in XML tree may be affected.");
        }
        if (options.focused_retest) {
            metadata["requested_url"]=url.absolute;
            const bool same_page=field(metadata,"url")==url.absolute;
            metadata["retest_observed"]=document_success && same_page && !limited && metadata["html"].asBool();
            const auto* metric=retests::metric(options.retest);
            if (retests::axe_rule(options.retest) && axe_source.empty()) {
                metadata["retest_observed"]=false;
                return metadata;
            }
            if (!metadata["retest_observed"].asBool() || (!metric && axe_source.empty())) return metadata;
            metadata["retest_observed"]=false;
            deadline=Clock::now()+std::chrono::seconds(options.timeout*(metric?5u:1u));
            Value world;
            world["frameId"]=frame_id;
            world["worldName"]="SiteAuditQuality";
            const auto id=call("Page.createIsolatedWorld",world)["executionContextId"];
            auto evaluate=[&](const string& code,bool wait=false) {
                Value input;
                input["expression"]=code;
                input["contextId"]=id;
                input["awaitPromise"]=wait;
                input["returnByValue"]=true;
                auto output=call("Runtime.evaluate",input);
                if (output.isMember("exceptionDetails")) throw std::runtime_error("Retest inspection failed");
                return output["result"]["value"];
            };
            if (metric) {
                evaluate(review::prepare,true);
                const auto first=evaluate(quality_snapshot);
                const auto timings=check_repeats(call,navigate,wait_events,set_cache,options,first,false);
                const auto& row=timings["metrics"][metric->key];
                if (!row["median"].isNumeric() || row["samples"].asUInt()<3) {
                    // The focused result needs three comparable cold observations.
                    return metadata;
                }
                Value proof=row;
                proof["metric"]=metric->label;
                proof["strict_budget"]=metric->warning;
                proof["value"]=row["median"];
                metadata["retest_evidence"]=proof;
                const auto value=proof["value"].asDouble();
                if (value>metric->warning) {
                    const bool near_miss=metric->is_near_miss(value);
                    report.add(near_miss?"near_miss":value>metric->error?"error":"warning",options.retest,url.absolute,
                        string(metric->label)+(near_miss?" was within 5% above target.":" exceeded the strict lab budget."),
                        {},0,metric->guidance,proof);
                }
                metadata["retest_observed"]=true;
            } else {
                Json::StreamWriterBuilder writer;
                evaluate("globalThis.__siteAuditFocusedAxe="+Json::writeString(writer,Value(options.retest.substr(5))));
                evaluate(axe_source);
                const auto result=evaluate(axe_audit,true);
                metadata["retest_evidence"]=result;
                for (const auto& issue:result["violations"]) {
                    const auto impact=field(issue,"impact");
                    report.add(impact=="serious" || impact=="critical"?"error":"warning",options.retest,url.absolute,
                               field(issue,"help"),{},0,"Inspect the failed selectors.",issue);
                }
                metadata["retest_observed"]=result["incomplete"].empty() &&
                    (result["passes"].asUInt()>0 || !result["violations"].empty());
            }
            return metadata;
        }
        if (metadata["html"].asBool()) {
            check_html(metadata, options);
            if (options.quality) {
                options.step("quality", url.absolute);
                auto assets = Value(Json::arrayValue);
                deadline = Clock::now() + std::chrono::seconds(options.timeout);
                unsigned sampled_files = 0;
                const auto final_address = parse_url(field(metadata, "url"));
                if (transport.isObject()) {
                    metadata["transport"]=transport;
                    if (transport["certificate_days_remaining"].isInt() && transport["certificate_days_remaining"].asInt()<14)
                        report.add("info","delivery.certificate_renewal",url.absolute,
                            "The observed certificate expires within two weeks.",{},0,
                            "Confirm automatic renewal and check the certificate served by the edge.",transport);
                }
                std::map<string,Value> origins;
                for (const auto& [id,transfer]:transfers) {
                    if (!transfer.address.starts_with("https://") && !transfer.address.starts_with("http://")) continue;
                    const auto address=parse_url(transfer.address);
                    if (!address || !final_address) continue;
                    auto& row=origins[address->origin];
                    row["origin"]=address->origin;
                    row["external"]=address->origin!=final_address->origin;
                    row["requests"]=row["requests"].asUInt()+1;
                    row["cookie_responses"]=row["cookie_responses"].asUInt()+unsigned(transfer.sets_cookie);
                    if (transfer.bytes) row["bytes"]=row["bytes"].asUInt64()+*transfer.bytes;
                    else row["pending"]=row["pending"].asUInt()+1;
                }
                std::vector<Value> costs;
                for (const auto& [origin,row]:origins) costs.push_back(row);
                std::stable_sort(costs.begin(),costs.end(),[](const auto& a,const auto& b){
                    return a["bytes"].asUInt64()>b["bytes"].asUInt64();
                });
                for (const auto& cost:costs) metadata["origin_costs"].append(cost);
                for (const auto& [request, transfer] : transfers) {
                    const auto it = quality_assets.find(transfer.address);
                    if (it == quality_assets.end() || !transfer.bytes) continue;
                    auto& asset = it->second;
                    if (transfer.status < 200 || transfer.status >= 300) continue;
                    asset["cold_transfer_bytes"] = asset["cold_transfer_bytes"].asUInt64() + *transfer.bytes;
                    if (*transfer.bytes && !transfer.browser_cache && !transfer.service_worker)
                        asset["network_requests"] = asset["network_requests"].asUInt() + 1;
                    const auto address = parse_url(transfer.address);
                    if (!options.deep || sampled_files >= 24 || *transfer.bytes > 256 * 1024 ||
                        !final_address || !address || address->origin != final_address->origin ||
                        lower(field(asset["headers"], "cache-control")).find("immutable") == string::npos ||
                        !asset["body_fingerprint"].isNull()) continue;
                    ++sampled_files;
                    Value input;
                    input["requestId"] = request;
                    try {
                        const auto response = call("Network.getResponseBody", input);
                        const auto body = field(response, "body");
                        if (response["body"].isString() && body.size() <= 384 * 1024) {
                            asset["body_fingerprint"] = body_fingerprint(body);
                            asset["fingerprint_base64"] = response["base64Encoded"].asBool();
                        }
                    } catch (const std::exception&) {
                        // Large or expired browser buffers can make an individual asset unavailable.
                        if (Clock::now() >= deadline) break;
                    }
                }
                for (const auto& [address, asset] : quality_assets) assets.append(asset);
                inspect_quality = false;
                Value vitals, accessibility;
                try {
                    deadline = Clock::now() + std::chrono::seconds(options.timeout);
                    Value world;
                    world["frameId"] = field(nav, "frameId").empty() ? frame_id : field(nav, "frameId");
                    world["worldName"] = "SiteAuditQuality";
                    const auto id = call("Page.createIsolatedWorld", world)["executionContextId"];
                    auto evaluate = [&](const string& expression, bool wait = false) {
                        Value input;
                        input["expression"] = expression;
                        input["contextId"] = id;
                        input["awaitPromise"] = wait;
                        input["returnByValue"] = true;
                        auto output = call("Runtime.evaluate", input);
                        if (output.isMember("exceptionDetails")) throw std::runtime_error("Page inspection script failed.");
                        return output["result"]["value"];
                    };
                    evaluate(quality_observer);
                    auto& conditions = metadata["conditions"];
                    conditions = evaluate(review::prepare, true);
                    if (!conditions.isObject()) conditions = Value(Json::objectValue);
                    conditions["cache"] = "Fresh browser context, cache enabled";
                    conditions["throttling"] = "None during navigation";
                    conditions["post_load_wait_ms"]=options.browser_wait;
                    conditions["cold_repeats"]="Cache bypass after first visit";
                    conditions["warm_repeats"]="Browser cache enabled";
                    vitals = evaluate(quality_snapshot);
                    try {
                        metadata["performance_detail"]=evaluate(experiments::snapshot);
                        if (!metadata["performance_detail"].isObject()) metadata["detail_unavailable"]=true;
                        auto& detail=metadata["performance_detail"];
                        auto opportunity=[&](const char* key,const char* rule,const char* message,const char* fix) {
                            if (detail.isObject() && detail[key].isArray() && !detail[key].empty())
                                report.add("info",rule,url.absolute,message,{},0,fix,detail[key]);
                        };
                        opportunity("hiddenImages","performance.hidden_download","Downloaded images were hidden at the sampled viewport.",
                            "Check responsive alternatives and inactive panels. Load the selected source when needed.");
                        opportunity("duplicateScripts","performance.repeated_script_tag","Multiple script elements reference the same resource.",
                            "Check whether initialization runs twice. Keep one loader unless repeated execution is intentional.");
                        opportunity("priorities","performance.offscreen_priority","High-priority images were far below the initial viewport.",
                            "Reserve high priority for critical visible images. Verify the effect on LCP before changing.");
                        if (detail.isObject() && !detail["obscured"].empty())
                            report.add("info","layout.control_overlap",url.absolute,
                                "Another control covers the center of a visible target.",{},0,
                                "Check the stacking order and hit area in the recorded viewport.",detail["obscured"]);
                        if (detail.isObject() && detail["requests"].isArray()) {
                            std::map<string,string> parents;
                            for (const auto& [id,t]:transfers) if (t.initiator.starts_with("https://") || t.initiator.starts_with("http://"))
                                parents[t.address.substr(0,t.address.find_first_of("?#"))]=t.initiator.substr(0,t.initiator.find_first_of("?#")).substr(0,512);
                            for (auto& row:detail["requests"]) if (auto it=parents.find(field(row,"url"));it!=parents.end())
                                row["initiator"]=it->second;
                        }
                        if (!options.experiments && metadata["performance_detail"].isObject())
                            metadata["performance_detail"].removeMember("tests");
                        if (options.deep) {
                            metadata["viewport_jpeg"]=thumbnail();
                            evaluate(R"JS((()=>{
                              siteAudit.initialBounds=new WeakMap();
                              for (const el of [...document.querySelectorAll('button,summary,[role=tab],[data-site-audit-menu]')].slice(0,500)){
                                const r=el.getBoundingClientRect();
                                siteAudit.initialBounds.set(el,[r.x/innerWidth,r.y/innerHeight,r.width/innerWidth,r.height/innerHeight]);
                              }
                            })())JS");
                        }
                    } catch (const std::exception&) {metadata["detail_unavailable"]=true;}
                    const auto hints = evaluate(performance_snapshot);
                    if (hints.isArray()) {
                        std::map<string, const Value*> by_url;
                        for (const auto& hint : hints) by_url.emplace(field(hint, "url"), &hint);
                        for (auto& asset : assets) {
                            auto it = by_url.find(field(asset, "url"));
                            if (it != by_url.end()) asset["timing_hint"] = *it->second;
                        }
                    }
                    if (std::ranges::any_of(assets, [](const Value& asset) { return asset["type"] == "Image"; })) {
                        const auto previews = evaluate(image_previews);
                        if (previews.isArray()) for (const auto& preview : previews) {
                            const auto address = field(preview, "url");
                            if (quality_assets.contains(address) && preview["data"].isString())
                                metadata["image_previews"][address] = preview["data"];
                        }
                    }
                    auto measure = [&](bool warm_run) {
                        deadline = Clock::now() + std::chrono::seconds(options.timeout * 5);
                        auto summary = check_repeats(call, navigate, wait_events, set_cache, options, vitals, warm_run);
                        metadata["measurements"][warm_run ? "warm" : "cold"] = summary;
                        return summary;
                    };
                    auto run_axe = [&] {
                        evaluate(axe_source);
                        accessibility = evaluate(axe_audit, true);
                        for (const auto* scheme : {"light", "dark"}) {
                            Value media;
                            media["features"][0]["name"] = "prefers-color-scheme";
                            media["features"][0]["value"] = scheme;
                            call("Emulation.setEmulatedMedia", media);
                            try {
                                evaluate("new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(r)))", true);
                                if (options.deep && lower(field(conditions,"scheme"))!=scheme)
                                    metadata["views"][scheme]=thumbnail();
                                const auto checks = evaluate(axe_audit, true);
                                auto& count = conditions["contrast_failures"][scheme];
                                count = 0;
                                for (const auto& issue : checks["violations"]) if (field(issue,"id") == "color-contrast") {
                                    count = issue["count"];
                                    if (lower(field(conditions, "scheme")) == scheme) continue;
                                    auto evidence = issue;
                                    evidence["theme"] = scheme;
                                    report.add("warning", "a11y.theme_contrast", url.absolute,
                                        string("Visible text fails contrast in ") + scheme + " mode.", {}, 0,
                                        "Check the reported foreground and background colors in this scheme.", evidence);
                                }
                            } catch (...) { call("Emulation.setEmulatedMedia"); throw; }
                        }
                        call("Emulation.setEmulatedMedia");
                    };
                    if (options.deep) {
                        auto& deep = metadata["deep"];
                        deep["browser_wait_ms"] = options.browser_wait;
                        deep["network_profile"] = "unthrottled";
                        deep["viewport"] = evaluate("({width:innerWidth,height:innerHeight,device_scale:devicePixelRatio})");
                        deep["observations"] = Value(Json::objectValue);
                        deep["baseline"] = vitals;
                        deep["baseline"].removeMember("text");
                        deep["index"] = evaluate(scenarios::index);
                        for (const auto& issue : deep["index"]["invalid_json_ld"]) {
                            report.add("warning", "seo.invalid_json_ld", url.absolute, "A rendered JSON-LD block is invalid.", {}, 0,
                                       "Correct the indicated script block and verify it against the vocabulary you use.", issue);
                        }
                        auto& steps = deep["observations"];
                        auto run = [&](const string& name, auto&& action) {
                            scenario = name;
                            deadline = Clock::now() + std::chrono::seconds(options.timeout);
                            options.step(name, url.absolute);
                            const auto start=Clock::now();
                            try {
                                auto result = action();
                                if (!result.isObject()) throw std::runtime_error("The browser did not return scenario evidence.");
                                auto& step = steps[name];
                                step = std::move(result);
                                if (!step.isMember("status")) step["status"] = "measured";
                            } catch (const std::exception& error) {
                                steps[name]["status"] = "incomplete";
                                steps[name]["reason"] = error.what();
                                report.incomplete_urls.insert(url.absolute);
                                report.complete = false;
                                steps[name]["scenario"] = name;
                                report.add("warning", "scenario.incomplete", url.absolute, "A browser scenario did not finish.", {}, 0,
                                           "Inspect the named scenario and retry with a longer timeout.", steps[name]);
                            }
                            deep["duration_ms"][name]=Json::Int64(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-start).count());
                        };
                        auto capture = [&] {
                            Value input;
                            input["format"] = "jpeg";
                            input["quality"] = 44;
                            const auto data = field(call("Page.captureScreenshot", input), "data");
                            return data.size() <= 180'000 ? data : string{};
                        };
                        // Keep initial axe before keyboard actions or viewport changes.
                        run("accessibility", [&] {
                            Value status;
                            if (axe_source.empty()) { status["status"] = "unavailable"; return status; }
                            run_axe();
                            status["rules_needing_review"] = accessibility["incomplete"].size();
                            return status;
                        });
                        run("review", [&] {return inspect_page(call,evaluate,wait_events);});
                        run("experience", [&] {
                            auto result=evaluate(experience::snapshot,true);
                            if (result.isMember("shingles")) {
                                Value sketch;
                                result.removeMember("shingles",&sketch);
                                metadata["content_sketch"]=sketch;
                            }
                            const auto check=[&](const char* key,const char* code,const char* message,const char* fix) {
                                if (result[key].empty()) {result.removeMember(key);return;}
                                Value evidence;
                                evidence[key]=result[key];
                                report.add("info",code,url.absolute,message,{},0,fix,evidence);
                            };
                            check("font_ranges","performance.font_subset","A loaded font range matches very few sampled characters.","Verify actual font bytes and language coverage. Consider splitting rarely used ranges without removing language support.");
                            check("covered_media","performance.covered_media","Large media was obscured at every sampled point.","Check whether the layer is needed before display. Defer hidden media when practical.");
                            check("anchors","layout.anchor_offset","An anchor may land beneath the header.","Open the fragment directly. Set scroll-padding-top on the scroller or scroll-margin-top on the destination.");
                            check("synthetic_links","a11y.synthetic_link","A link role lacks a native destination.","Use an anchor with href so users can copy the URL or open a new tab.");
                            check("duplicate_regions","a11y.duplicate_live_regions","Live regions contain identical messages.","Check with a screen reader and announce each update through one region.");
                            check("double_views","analytics.duplicate_view","Two page views targeted the same property and location within half a second.","Check for overlapping automatic and manual page views.");
                            check("wide_title","seo.title_preview","The title exceeds a 600 px search preview.","Place important words first. Check the preview before shortening the title.");
                            result["image_candidates"]=evaluate(experience::images);
                            check("image_candidates","performance.responsive_image","A smaller candidate covers the displayed image at this pixel density.","Compare sizes with the actual slot width on a fresh load. Account for intentional zoom or cropping.");
                            result["clipped_text"]=evaluate(experience::spacing,true);
                            check("clipped_text","a11y.text_spacing","Increased text spacing caused clipping.","Allow wrapping and replace fixed heights with minimum heights.");
                            return result;
                        });
                        run("scroll", [&] {
                            Value result;
                            const auto before = capture();
                            evaluate("siteAudit.frames=[];siteAudit.phase='scroll'; siteAudit.shifts=[];requestAnimationFrame(function tick(t){if(siteAudit.phase==='scroll'){siteAudit.frames.push(t);requestAnimationFrame(tick)}}); siteAudit.scrollEnd=false");
                            for (unsigned step = 1; step <= 6; ++step) {
                                if (!evaluate("(async()=>{siteAudit.scrollStep=" + std::to_string(step) +
                                    "; const y=scrollY; scrollBy({top:Math.max(240,innerHeight*.8),behavior:'instant'});"
                                    " await siteAudit.wait(190); siteAudit.scrollEnd=scrollY===y; return !siteAudit.scrollEnd})()", true).asBool()) break;
                            }
                            evaluate("siteAudit.phase=''");
                            result["frames"]=evaluate(R"JS((()=>{
                              const times=siteAudit.frames, gaps=times.slice(1).map((t,i)=>t-times[i]).sort((a,b)=>a-b);
                              if(gaps.length<12)return null;
                              const median=gaps[Math.floor(gaps.length/2)];
                              return {samples:gaps.length,median_ms:Math.round(median*10)/10,worst_ms:Math.round(gaps.at(-1)),
                                stalls:gaps.filter(n=>n>Math.max(32,median*2.5)).length};
                            })())JS");
                            if (result["frames"]["stalls"].asUInt()>=3)
                                report.add("info","performance.scroll_stalls",url.absolute,"Scrolling repeatedly missed the observed frame cadence.",{},0,
                                    "Profile scroll listeners, forced layouts and repaint regions on a physical device.",result["frames"]);
                            result["shifts"] = evaluate("siteAudit.shifts");
                            double maximum = 0, window = 0, first = 0, last = 0;
                            for (const auto& shift : result["shifts"]) {
                                const auto now = shift["at_ms"].asDouble();
                                if (now - last >= 1000 || now - first >= 5000 || window == 0) { first = now; window = 0; }
                                last = now;
                                window += shift["value"].asDouble();
                                maximum = std::max(maximum, window);
                            }
                            result["post_load_cls"] = maximum;
                            result["scroll_steps"] = evaluate("siteAudit.scrollStep ?? 0");
                            result["reached_end"] = evaluate("siteAudit.scrollEnd");
                            if (maximum >= .0315) {
                                result["before_jpeg"] = before;
                                result["after_jpeg"] = capture();
                                finding(maximum > .10 ? "error" : "warning", "performance.post_load_cls",
                                        "Content shifted while scrolling after load.", result);
                            }
                            evaluate("scrollTo({top:0,behavior:'instant'})");
                            return result;
                        });
                        auto key = [&](const string& name, unsigned code, unsigned modifiers = 0) {
                            Value input;
                            input["key"] = name;
                            input["code"] = name;
                            input["windowsVirtualKeyCode"] = code;
                            input["modifiers"] = modifiers;
                            input["type"] = "rawKeyDown";
                            call("Input.dispatchKeyEvent", input);
                            input["type"] = "keyUp";
                            call("Input.dispatchKeyEvent", input);
                        };
                        for (bool slow : {false,true}) run(slow ? "slow-controls" : "controls", [&] {
                            deadline=Clock::now()+std::chrono::seconds(std::max(options.timeout,75u));
                            return profile_controls(call,evaluate,key,wait_events,slow);
                        });
                        run("keyboard", [&] {
                            Value result;
                            result["focus"] = Value(Json::arrayValue);
                            std::set<string> visited;
                            for (unsigned i = 0; i < 16; ++i) {
                                key("Tab", 9);
                                auto focused = evaluate(scenarios::focus);
                                const auto selector = field(focused, "selector");
                                if (selector.empty()) continue;
                                if (!visited.insert(selector).second) break;
                                result["focus"].append(focused);
                                if (focused["visible_cue"].isBool() && !focused["visible_cue"].asBool())
                                    result["focus_indicator_review"].append(focused["selector"]);
                                if (focused["skip_link"].isBool() && focused["skip_link"].asBool() &&
                                    !result.isMember("skip_link")) {
                                    key("Enter", 13);
                                    const auto outcome = evaluate(R"JS((() => {
                                      let target;
                                      try { target = document.getElementById(decodeURIComponent(location.hash.slice(1))); }
                                      catch { return false; }
                                      return Boolean(target && (target === document.activeElement || target.contains(document.activeElement)));
                                    })())JS");
                                    result["skip_link"]["focus_moved"] = outcome;
                                    result["skip_link"]["selector"] = selector;
                                    if (outcome.isBool() && !outcome.asBool())
                                        report.add("warning", "a11y.skip_link_focus", url.absolute,
                                                   "The skip link did not move keyboard focus to its destination.", {}, 0,
                                                   "Give the destination a focusable target and confirm that Tab continues in the main content.",
                                                   result["skip_link"]);
                                }
                                if (focused["covered"].asBool() || focused["outside_modal"].asBool())
                                    report.add("warning", "a11y.focus_obscured", url.absolute,
                                        "A keyboard focus target appears obscured or outside the active modal.", {}, 0,
                                        "Check the focused control while tabbing and move overlays or focus as needed.", focused);
                            }
                            key("Tab", 9, 8);
                            result["reverse_focus"] = evaluate(scenarios::focus);
                            result["focus_targets"] = static_cast<Json::UInt>(visited.size());
                            result["maximum_forward_steps"] = 16;
                            result["status"] = visited.empty() ? "needs review" : "measured";
                            return result;
                        });
                        run("interactions", [&] {
                            Value result;
                            const auto actions = evaluate(scenarios::safe_actions);
                            result["actions"] = Value(Json::arrayValue);
                            for (Json::ArrayIndex i = 0; i < actions.size(); ++i) {
                                auto action = actions[i];
                                auto kind = field(action, "action");
                                const auto ref = "siteAudit.actions[" + std::to_string(i) + "].element";
                                evaluate("siteAudit.phase='interaction:" + kind + "'; " + ref + ".focus({preventScroll:true})");
                                evaluate("siteAudit.actionBefore=performance.now()");
                                if (kind == "search") {
                                    Value input;
                                    input["text"] = "audit";
                                    call("Input.insertText", input);
                                } else {
                                    key("Enter", 13);
                                }
                                const auto paint = evaluate("(async()=>{await new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(r)));"
                                    " return performance.now()-siteAudit.actionBefore})()", true);
                                action["next_paint_probe_ms"] = paint;
                                wait_events(180);
                                if (kind == "menu") {
                                    if (!axe_source.empty()) {
                                        auto opened = evaluate(axe_audit, true);
                                        Value initial(Json::objectValue);
                                        for (const auto& rule : accessibility["violations"]) initial[field(rule, "id")] = rule["count"];
                                        for (const auto& rule : opened["violations"]) {
                                            const auto name = field(rule, "id");
                                            if (rule["count"].asUInt() > initial[name].asUInt())
                                                report.add("warning", "a11y.open_state." + name, url.absolute, field(rule, "help"), {}, 0,
                                                           "Open the indicated component and review the new axe violations.", rule);
                                        }
                                        action["manual_rules"] = opened["incomplete"].size();
                                    }
                                    const auto modal_focus = evaluate(scenarios::focus);
                                    if (modal_focus["outside_modal"].asBool())
                                        report.add("warning", "a11y.modal_initial_focus", url.absolute,
                                                   "Keyboard focus remained outside the open modal.", {}, 0,
                                                   "Move focus inside the modal when opening it.", modal_focus);
                                    const auto modal_open = evaluate("Boolean(globalThis.auditModal=[...document.querySelectorAll('dialog[open],[role=dialog],[aria-modal=true]')].find(el=>el.getClientRects().length&&!el.closest('[hidden],[inert],[aria-hidden=true]')))");
                                    if (modal_open.isBool() && modal_open.asBool()) {
                                        key("Tab", 9);
                                        const auto tab = evaluate(scenarios::focus);
                                        if (tab["outside_modal"].asBool())
                                            report.add("warning", "a11y.modal_focus_escape", url.absolute,
                                                       "Tab moved focus outside the open modal.", {}, 0,
                                                       "Keep keyboard focus inside the modal until it closes.", tab);
                                        action["modal_tested"] = true;
                                    }
                                }
                                if (action["modal_tested"].asBool()) {
                                    action["focus_before_escape"] = evaluate(scenarios::focus);
                                    key("Escape", 27);
                                    wait_events(180);
                                    action["focus_after_escape"] = evaluate(scenarios::focus);
                                    const auto open = evaluate("Boolean(globalThis.auditModal?.isConnected && auditModal.getClientRects().length && !auditModal.closest('[hidden],[aria-hidden=true]'))");
                                    if (open.isBool() && open.asBool())
                                        finding("warning", "a11y.modal_escape", "The modal remained open after pressing Escape.", action);
                                    else if (field(action["focus_after_escape"], "selector") != field(action, "selector"))
                                        finding("warning", "a11y.modal_focus_return", "Closing the modal did not restore focus to the opener.", action);
                                }
                                if (kind == "search")
                                    evaluate(ref + ".value=''; " + ref + ".dispatchEvent(new Event('input',{bubbles:true}))");
                                result["actions"].append(action);
                            }
                            evaluate("siteAudit.phase=''");
                            result["event_timings"] = evaluate("siteAudit.events");
                            for (const auto& timing : result["event_timings"])
                                if (timing["duration_ms"].asDouble() >= 210)
                                    finding("warning", "performance.slow_interaction", "An audited interaction exceeded 200 ms.", timing);
                            if (actions.empty()) result["status"] = "no eligible controls";
                            return result;
                        });
                        run("layout", [&] {
                            Value result;
                            const auto apply = [&](int width, int height, double dpr) {
                                Value screen;
                                screen["width"] = width; screen["height"] = height;
                                screen["deviceScaleFactor"] = dpr; screen["mobile"] = false;
                                call("Emulation.setDeviceMetricsOverride", screen);
                            };
                            std::map<int,bool> widths;
                            for (const auto& [width,height] : {std::pair{1280,900}, {640,450}, {780,375}, {375,780}}) {
                                apply(width,height,1);
                                evaluate("new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(r)))",true);
                                if (width==375) {
                                    metadata["views"]["mobile"]=thumbnail();
                                    apply(width,height,2);
                                    wait_events(200);
                                    const auto images=evaluate(experience::images);
                                    if (images.isArray() && !images.empty())
                                        report.add("info","performance.mobile_candidate",url.absolute,
                                            "A smaller source covers the mobile image slot at 2× density.",{},0,
                                            "Verify sizes on a fresh mobile navigation. Resizing can reuse a previously downloaded larger source.",images);
                                    apply(width,height,1);
                                    evaluate("new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(r)))",true);
                                }
                                auto sample=evaluate(scenarios::layout);
                                sample["height"]=height;
                                if (height == 900 && sample["viewport_width"].asInt() == width)
                                    widths[width] = sample["document_width"].asInt() > width+4;
                                if (sample["document_width"].asInt()>width+4) {
                                    Value issue;
                                    issue["viewport_width"]=width;
                                    issue["document_width"]=sample["document_width"];
                                    report.add("info","a11y.viewport_overflow",url.absolute,
                                        "Page width exceeds the viewport.",{},0,
                                        "Inspect fixed widths and long text. Keep intentional horizontal scrolling inside its component.",issue);
                                }
                                result["viewports"].append(sample);
                            }
                            // Hold height fixed while narrowing transitions. Do not
                            // infer untested ranges or compare different orientations.
                            auto overflow = [&](int width) -> std::optional<bool> {
                                apply(width,900,1);
                                evaluate("new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(r)))",true);
                                const auto view = evaluate(scenarios::layout);
                                if (view["viewport_width"].asInt()!=width || !view["document_width"].isNumeric()) return {};
                                return view["document_width"].asInt()>width+4;
                            };
                            if (!widths.empty()) {
                                for (int w : {360,480,640,768,900,1024})
                                    if (auto state=overflow(w)) widths[w]=*state;
                                int budget=22;
                                for (auto it=widths.begin();std::next(it)!=widths.end() && budget>0;++it) {
                                    const auto next=std::next(it);
                                    if (it->second==next->second) continue;
                                    int lo=it->first,hi=next->first;
                                    while (lo+1<hi && budget>0) {
                                        --budget;
                                        const int mid=lo+(hi-lo)/2;
                                        const auto state=overflow(mid);
                                        if (!state) break;
                                        if (*state==it->second) lo=mid; else hi=mid;
                                    }
                                    if (lo+1!=hi) continue;
                                    Value boundary;
                                    boundary["overflow_width_px"]=it->second?lo:hi;
                                    boundary["fitting_width_px"]=it->second?hi:lo;
                                    boundary["height_px"]=900;
                                    result["boundaries"].append(boundary);
                                    report.add("info","layout.overflow_boundary",url.absolute,
                                        "Horizontal overflow changes at adjacent viewport widths.",{},0,
                                        "Resize between the two recorded widths and inspect fixed widths, grid tracks and unwrapped text.",boundary);
                                }
                            }
                            apply(320, 780, 1);
                            evaluate("new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(r)))", true);
                            result["reflow"] = evaluate(scenarios::layout);
                            const auto& reflow = result["reflow"];
                            if (reflow["document_width"].asInt() > reflow["viewport_width"].asInt() + 4 ||
                                !reflow["clipped_controls"].empty()) {
                                result["screenshot_jpeg"] = capture();
                                finding("warning", "a11y.narrow_reflow", "The page appears to overflow at 320 CSS pixels.", result);
                            }
                            call("Emulation.clearDeviceMetricsOverride");
                            return result;
                        });
                        run("frontend", [&] {
                            auto result = evaluate(frontend_inspection);
                            if (!result["counts"].isObject()) throw std::runtime_error("CSS and DOM evidence was unavailable.");
                            audit_frontend(url, result, report);
                            return result;
                        });
                        run("coverage", [&] {
                            Value result;
                            using Interval=std::pair<unsigned,unsigned>;
                            std::map<string,std::vector<Interval>> css_ranges;
                            auto covered=[](std::vector<Interval>& ranges) {
                                std::ranges::sort(ranges);
                                unsigned last=0, total=0;
                                for (const auto& [start,end]:ranges) if (end>std::max(start,last)) {
                                    total+=end-std::max(start,last);last=end;
                                }
                                return total;
                            };
                            auto estimate=[&](Value& row,const string& address,unsigned length,unsigned unused) {
                                const auto match=quality_assets.find(address);
                                if (!length || unused>length || match==quality_assets.end()) return;
                                const auto bytes=match->second["cold_transfer_bytes"].asUInt64();
                                if (!bytes) return;
                                row["transfer_bytes"]=bytes;
                                row["observed_on"].append(url.absolute);
                                const auto estimate=static_cast<Json::UInt64>(double(bytes)*unused/length);
                                row["estimated_unused_bytes"]=estimate;
                                if (estimate>=32768 && double(unused)/length>=.4)
                                    report.add("info","performance.asset_coverage",address,"A large share of this file was unused in tested states.",{},0,
                                        "Review coverage across routes before splitting shared code. Defer feature-specific imports and styles until needed.",row);
                            };
                            const auto styles = call("CSS.stopRuleUsageTracking")["ruleUsage"];
                            std::map<string, std::pair<unsigned, unsigned>> css;
                            for (const auto& range : styles) {
                                const auto it = stylesheet_urls.find(field(range, "styleSheetId"));
                                if (it == stylesheet_urls.end() || it->second.empty()) continue;
                                auto& [seen, used] = css[it->second];
                                ++seen;
                                if (range["used"].asBool()) {
                                    ++used;
                                    css_ranges[it->second].emplace_back(range["startOffset"].asUInt(),range["endOffset"].asUInt());
                                }
                            }
                            for (const auto& [address, counts] : css) {
                                Value row;
                                row["url"] = address; row["rules"] = counts.first; row["used_rules"] = counts.second;
                                const auto length=sheet_lengths[address], applied=covered(css_ranges[address]);
                                if (length>=applied) estimate(row,address,length,length-applied);
                                result["stylesheets"].append(row);
                            }
                            const auto scripts = call("Profiler.takePreciseCoverage")["result"];
                            for (const auto& script : scripts) {
                                const auto address = field(script, "url");
                                if (!parse_url(address) || result["scripts"].size() >= 150) continue;
                                unsigned count = 0, used = 0, length=0;
                                std::vector<Interval> unused;
                                for (const auto& function : script["functions"]) {
                                    if (function["ranges"].empty()) continue;
                                    ++count;
                                    for(const auto& range:function["ranges"]) {
                                        const auto end=range["endOffset"].asUInt();
                                        length=std::max(length,end);
                                        if(!range["count"].asUInt64()) unused.emplace_back(range["startOffset"].asUInt(),end);
                                    }
                                    if (function["ranges"][0]["count"].asUInt64() > 0) ++used;
                                }
                                Value row;
                                row["url"] = address; row["functions"] = count; row["called_functions"] = used;
                                estimate(row,address,length,covered(unused));
                                result["scripts"].append(row);
                            }
                            call("Profiler.stopPreciseCoverage");
                            result["preloads"] = evaluate(scenarios::preload);
                            for (const auto& preload : result["preloads"])
                                if (preload["transfers"].asUInt() > 1)
                                    report.add("warning", "performance.preload_repeat_transfer", url.absolute,
                                               "A preloaded URL transferred more than once in the tested scenarios.", {}, 0,
                                               "Check matching credentials, resource type and cache policy.", preload);
                            return result;
                        });
                        const auto violations=evaluate("reviewState.errors");
                        if (violations.isArray()) for (const auto& violation:violations)
                            finding(violation["disposition"]=="report"?"info":"error","browser.csp_event",
                                    "CSP violation during browser checks: "+field(violation,"directive"),violation);
                        // Finish document-local scenarios before leaving this execution context.
                        run("navigation", [&] {
                            return check_history(call, evaluate, wait_events, url, report);
                        });
                        run("repeats", [&] {
                            return measure(false);
                        });
                        run("warm-cache", [&] {
                            return check_revisit(navigate, wait_events, set_cache, options, assets);
                        });
                        run("warm-timings", [&] { return measure(true); });
                        const auto& setup = std::as_const(report.diagnostics)["site_setup"]["manifest"];
                        if (field(setup, "status") == "parsed") {
                            const auto launch = parse_url(field(setup, "start_url"));
                            if (launch && launch->origin == url.origin &&
                                (launch->absolute == url.absolute || url.absolute == field(std::as_const(report.diagnostics)["site_setup"], "page"))) {
                                run("app-offline", [&] {
                                    return check_app_offline(call, navigate, wait_events, *launch);
                                });
                            }
                        }
                        run("fallbacks", [&] {
                            Value result;
                            if (endpoints.empty()) {result["status"]="No same-origin GET requests observed";return result;}
                            Value rules=interception;
                            rules["patterns"][1]["resourceType"]="Fetch";
                            rules["patterns"][2]["resourceType"]="XHR";
                            call("Fetch.enable",rules);
                            try {
                                for (const auto& endpoint:endpoints) {
                                    deadline=Clock::now()+std::chrono::seconds(options.timeout);
                                    blocked_api=endpoint;
                                    intercepted=false;
                                    navigate("about:blank");
                                    navigate(url.absolute);
                                    wait_events(1800);
                                    Value query;
                                    query["returnByValue"]=true;
                                    query["expression"]=R"JS((()=>({
                                      busy:[...document.querySelectorAll('[aria-busy=true],progress:not([value]),[role=progressbar]')].some(el=>el.getClientRects().length),
                                      error_message:[...document.querySelectorAll('[role=alert],[data-error]')].some(el=>el.getClientRects().length&&el.innerText.trim()),
                                      has_text:(document.querySelector('main')||document.body)?.innerText.trim().length>40
                                    }))())JS";
                                    auto observed=call("Runtime.evaluate",query)["result"]["value"];
                                    if (intercepted && observed["busy"].asBool()) {
                                        wait_events(2000);
                                        observed=call("Runtime.evaluate",query)["result"]["value"];
                                        observed["followup_ms"]=3800;
                                    }
                                    observed["path"]=endpoint.substr(0,endpoint.find('?'));
                                    observed["blocked"]=intercepted;
                                    result["requests"].append(observed);
                                    if(intercepted && !observed["error_message"].asBool() &&
                                        (observed["busy"].asBool() || !observed["has_text"].asBool()))
                                        report.add("info","browser.api_fallback",url.absolute,"The page may lack an API failure fallback.",{},0,
                                            "Block this request and check for a visible retry or offline state after 1.8 seconds.",observed);
                                }
                            } catch (...) { blocked_api.clear();call("Fetch.enable",interception);throw; }
                            blocked_api.clear();
                            call("Fetch.enable",interception);
                            return result;
                        });
                        if (options.crux) deep["field"] = field_vitals(url, options.timeout);
                        scenario.clear();
                    } else {
                        if (!axe_source.empty()) {
                            options.step("accessibility", url.absolute);
                            run_axe();
                        }
                        options.step("frontend", url.absolute);
                        evaluate(scenarios::boot);
                        auto frontend = evaluate(frontend_inspection);
                        if (frontend["counts"].isObject()) {
                            audit_frontend(url, frontend, report);
                            metadata["frontend"] = std::move(frontend);
                        }
                        options.step("repeats", url.absolute);
                        measure(false);
                        options.step("warm-cache", url.absolute);
                        measure(true);
                    }
                } catch (const std::exception& error) {
                    report.complete = false;
                    report.incomplete_urls.insert(url.absolute);
                    report.add("warning", "quality.browser_incomplete", url.absolute, error.what(), {}, 0,
                               "Retry with a longer browser timeout and check whether the page finishes loading.");
                }
                const auto& cold = std::as_const(metadata)["measurements"]["cold"]["metrics"];
                if (!vitals.isObject()) vitals = Value(Json::objectValue);
                if (cold["lcp_ms"]["median"].asDouble() != vitals["lcp_ms"].asDouble() || cold["ttfb_ms"]["median"].asDouble() != vitals["ttfb_ms"].asDouble()) vitals.removeMember("lcp_url");
                for (const auto* name : {"lcp_ms","ttfb_ms","cls","blocking_ms"}) {
                    vitals["sample_counts"][name] = cold[name]["samples"];
                    vitals[name] = cold[name]["samples"].asUInt() >= 3 ? cold[name]["median"] : Value{};
                }
                if (!cdn.empty()) {
                    metadata["cdn"]=cdn;
                    for (const auto& address:cdn.getMemberNames()) {
                        const auto& row=cdn[address];
                        if (row["misses"].asUInt()<3 || row["hits"].asUInt()) continue;
                        Value evidence=row;
                        evidence["observed_on"].append(url.absolute);
                        report.add("info","cdn.repeated_miss",address,"All classified CDN samples missed across at least three requests.",{},0,
                            "Check cache eligibility and TTL. Keep private or personalized responses out of shared caches.",evidence);
                        if (row["variants"].asUInt()>1 || !field(row,"vary").empty())
                            report.add("info","cdn.key_variants",address,"Cache key variation may contribute to repeated misses.",{},0,
                                "Compare query variants and Vary inputs. Only normalize keys when the response is identical.",evidence);
                    }
                }
                metadata["quality"] = audit_quality(options, url, vitals, assets, accessibility, report);
            }
        }
        metadata["findings"] = emitted;
        metadata["requested_url"] = url.absolute;
        return metadata;
    }

    Value profile_controls(auto& call, auto& evaluate, auto& key, auto& wait_events, bool slow) {
        Value result;
        result["profile"] = slow ? "4× CPU slowdown, 150 ms latency, 1.6 Mbps down, 750 kbps up" : "Unthrottled";
        const auto controls = evaluate(review::controls);
        if (!controls.isArray() || controls.empty()) { result["status"] = "No eligible controls"; return result; }
        auto throttle = [&](bool on) {
            Value cpu, network;
            cpu["rate"] = on ? 4 : 1;
            call("Emulation.setCPUThrottlingRate", cpu);
            network["offline"] = false;
            network["latency"] = on ? 150 : 0;
            network["downloadThroughput"] = on ? 200000 : -1;
            network["uploadThroughput"] = on ? 93750 : -1;
            call("Network.emulateNetworkConditions", network);
        };
        auto metrics = [&] {
            Value values;
            const auto response = call("Performance.getMetrics");
            for (const auto& metric : response["metrics"]) values[field(metric,"name")] = metric["value"];
            return values;
        };
        call("Performance.enable");
        try {
            if (slow) throttle(true);
            for (Json::ArrayIndex i = 0; i < controls.size(); ++i) {
                auto row = controls[i];
                if (slow) row["bounds"]=evaluate("siteAudit.initialBounds?.get(siteAudit.probes["+std::to_string(i)+"].el) || null");
                std::vector<double> times;
                Value memory(Json::arrayValue);
                bool clipped = false, keyboard = false, touch = false, mouse = false;
                for (unsigned trial=0; trial<(slow?3u:1u); ++trial) for (const string mode : {"mouse","keyboard","touch"}) {
                    evaluate("siteAudit.mode='" + mode + "'");
                    const auto point = evaluate(string(review::start) + "(" + std::to_string(i) + ")");
                    if (!point.isObject() || !point["x"].isNumeric()) continue;
                    const auto before = metrics();
                    Value pos;
                    pos["x"] = point["x"]; pos["y"] = point["y"];
                    if (mode == "keyboard") {
                        if (!point["tip"].asBool()) key("Enter",13);
                    } else if (mode == "touch") {
                        Value event;
                        event["type"] = "touchStart"; event["touchPoints"].append(pos);
                        call("Input.dispatchTouchEvent",event);
                        event["type"] = "touchEnd"; event["touchPoints"].clear();
                        call("Input.dispatchTouchEvent",event);
                    } else {
                        pos["type"] = "mouseMoved";
                        call("Input.dispatchMouseEvent",pos);
                        if (!point["tip"].asBool()) {
                            pos["button"]="left"; pos["clickCount"]=1;
                            pos["type"]="mousePressed"; call("Input.dispatchMouseEvent",pos);
                            pos["type"]="mouseReleased"; call("Input.dispatchMouseEvent",pos);
                        }
                    }
                    auto sample = evaluate(review::finish,true);
                    const auto after = metrics();
                    for (const auto* name : {"LayoutDuration","RecalcStyleDuration","TaskDuration"})
                        if (before[name].isNumeric() && after[name].isNumeric())
                            sample[string(name)+"_ms"] = (after[name].asDouble()-before[name].asDouble())*1000;
                    if (sample["open_ms"].isNumeric()) times.push_back(sample["open_ms"].asDouble());
                    clipped |= sample["clipped"].asBool();
                    if (mode=="mouse") mouse|=sample["visible"].asBool();
                    if (mode=="keyboard") keyboard|=sample["visible"].asBool();
                    if (mode=="touch") touch|=sample["visible"].asBool();
                    row[mode].append(sample);
                    pos["type"]="mouseMoved"; pos["x"]=0; pos["y"]=0;
                    call("Input.dispatchMouseEvent",pos);
                    evaluate(review::reset);
                    wait_events(80);
                    if (slow && mode=="touch") {
                        const auto settled=metrics();
                        if (settled["JSHeapUsedSize"].isNumeric() && settled["Nodes"].isNumeric()) {
                            Value point;
                            point["heap_bytes"]=settled["JSHeapUsedSize"];
                            point["nodes"]=settled["Nodes"];
                            memory.append(point);
                        }
                    }
                }
                if (slow) for (const auto* mode:{"mouse","keyboard","touch"}) {
                    const auto& samples=std::as_const(row)[mode];
                    if (samples.size()!=3 || !samples[0]["open_ms"].isNumeric() || !samples[1]["open_ms"].isNumeric() ||
                        !samples[2]["open_ms"].isNumeric()) continue;
                    const auto first=samples[0]["open_ms"].asDouble(), mid=samples[1]["open_ms"].asDouble(), last=samples[2]["open_ms"].asDouble();
                    if (last>first+150 && mid>first+50 && last>mid+50) {
                        Value evidence;
                        evidence["selector"]=row["selector"]; evidence["input"]=mode;
                        for (auto v:{first,mid,last}) evidence["open_ms"].append(v);
                        report.add("info","performance.control_degradation",url.absolute,"A control slowed down in three consecutive cycles.",{},0,
                            "Repeat the action and check for accumulating event listeners or retained DOM nodes.",evidence);
                    }
                }
                if (memory.size()==3) {
                    row["after_reset"]=memory;
                    auto growth=[&](const char* key,double minimum) {
                        return memory[1][key].asDouble()>memory[0][key].asDouble()+minimum &&
                               memory[2][key].asDouble()>memory[1][key].asDouble()+minimum;
                    };
                    if (growth("nodes",100) && growth("heap_bytes",512*1024)) {
                        Value evidence;
                        evidence["selector"]=row["selector"];
                        evidence["after_reset"]=memory;
                        report.add("info","performance.control_growth",url.absolute,
                            "Heap and node counts grew after three interaction cycles.",{},0,
                            "Repeat with garbage collection between cycles. Check retained nodes and listeners before diagnosing a leak.",evidence);
                    }
                }
                std::ranges::sort(times);
                if (times.size()>=3) {
                    row["median_open_ms"]=(times[(times.size()-1)/2]+times[times.size()/2])/2;
                    if (times.back()>300 && times.back()-times.front()>200)
                        finding("info","performance.variable_switch","Control timing varied by more than 200 ms across input methods.",row);
                }
                if (times.size()>=3 && row["median_open_ms"].asDouble()>=210)
                    finding("warning","performance.view_switch","A control took over 210 ms to display its target.",row);
                if (clipped) finding("warning","a11y.popup_clipped","A popup extended outside the viewport.",row);
                if (mouse && !touch && !keyboard && row.isMember("touch") && row.isMember("keyboard"))
                    finding("warning","a11y.pointer_only","Only the pointer probe revealed this control’s content.",row);
                result["controls"].append(row);
            }
        } catch (...) { if (slow) throttle(false); throw; }
        if (slow) throttle(false);
        return result;
    }

    Value inspect_page(auto& call, auto& evaluate, auto& wait_events) {
        auto result = evaluate(review::inspect);
        result["worker"]=evaluate(R"JS((async()=>{
          if (!navigator.serviceWorker) return {status:"Unavailable"};
          try {
            const registration=await navigator.serviceWorker.getRegistration();
            if (!registration) return {status:"No matching registration"};
            return {scope:new URL(registration.scope).pathname,controlled:!!navigator.serviceWorker.controller,
              update_via_cache:registration.updateViaCache,waiting:!!registration.waiting};
          } catch { return {status:"Registration unavailable"} }
        })())JS",true);
        auto notify = [&](const char* key, const char* rule, const char* message, const char* fix) {
            if (result[key].empty()) return;
            Value evidence;
            evidence[key]=result[key];
            report.add("info",rule,url.absolute,message,{},0,fix,evidence);
        };
        notify("language_tag","i18n.language_tag","The browser could not parse the document language tag.",
               "Check the BCP 47 tag on html, including hyphens between language and region.");
        notify("direction","i18n.direction","Check the document reading direction.",
               "Use dir=rtl for right-to-left pages and dir=auto for mixed user text.");
        notify("unlabelled","forms.label","Visible fields have no obvious label.",
               "Associate a visible label with each field using for and id.");
        notify("autofill","forms.autocomplete","Fields omit an explicit autocomplete purpose.",
               "For personal details use email, tel, current-password or new-password as applicable.");
        notify("keyboard_hint","forms.keyboard","A text field requests email or telephone autofill without a matching keyboard.",
               "Set type or inputmode to email or tel.");
        notify("error_link","forms.error_link","Invalid fields lack an explicit link to error text.",
               "Connect the error with aria-describedby or aria-errormessage and test the announcement.");
        notify("paste","forms.paste","Inline code may cancel paste.",
               "Allow password managers and clipboard input. Validate the resulting value.");
        notify("focus_order","a11y.focus_order","Positive tabindex changes keyboard order.",
               "Match DOM order to reading order and remove positive tabindex values.");
        notify("rich_fields","seo.rich_fields","Structured data may be missing rich result fields.",
               "Check the listed fields against the complete linked graph before adding markup.");
        notify("low_priority_lcp","performance.low_priority_lcp","The largest paint image explicitly requests low priority.",
               "Remove the low priority hint and compare median LCP before raising priority.");
        notify("lcp_connection","performance.lcp_connection","Connecting to the largest paint image origin took over 100 ms.",
               "Test a preconnect link for this origin early in the head and compare cold loads.");
        notify("reader_gaps","copy.reader_gap","Removing inline controls changes the text.",
               "Check the extracted sentence. Keep essential wording outside controls or provide an equivalent text alternative.");
        notify("expired","copy.past_deadline","An expiry label or countdown references a past date.",
               "Confirm whether this offer or event is still active. Mark archived material clearly.");
        notify("small_targets","a11y.small_target","Some control boxes are smaller than 44 CSS pixels.",
               "Check hit areas and spacing on touch devices. Extend padding where adjacent controls are hard to select.");
        notify("hover_only","a11y.hover_only","A hover handler has no obvious keyboard equivalent.",
               "Test focus and tap access. Provide a keyboard trigger and a dismissal method.");
        notify("fonts","performance.font_display","Loaded fonts use auto or block display.",
               "Check text visibility during a slow load. Consider swap or optional with matched fallback metrics.");
        notify("heading_font_without_preload","performance.heading_font","A heading uses a downloaded font without a font preload.",
               "Verify the font request is late before preloading the exact critical WOFF2 with crossorigin.");
        notify("effects","performance.large_effect","Large blur layers or a background LCP image need review.",
               "Inspect decode and paint in a trace. Reduce the filtered area or resize the background to its displayed size.");
        if (!document_request.empty()) try {
            Value request; request["requestId"]=document_request;
            const auto response=call("Network.getResponseBody",request);
            const auto body=field(response,"body");
            if (!response["base64Encoded"].asBool() && !body.empty() && body.size()<=512*1024) {
                Json::StreamWriterBuilder writer;
                result["render"]=evaluate(string(review::compare)+"("+Json::writeString(writer,Value(body))+")");
                if (result["render"]["font_signal"].isString())
                    report.add("info","performance.font_render",url.absolute,field(result["render"],"font_signal"),{},0,
                        "Replay the load with a filmstrip. Check font-display and align fallback metrics.",result["render"]["font_samples"]);
                if (result["render"]["after_download_ms"].asDouble()>200 && !result["effects"].empty())
                    report.add("info","performance.image_render_gap",url.absolute,"LCP followed image transfer by over 200 ms on a page with large visual effects.",{},0,
                        "Inspect decode, main-thread work and raster tasks in a trace. Compare with blur disabled before attributing the delay.",result["render"]);
                if (!result["render"]["changes"].empty())
                    report.add("info","copy.rendered_change",url.absolute,"Server text changed after scripts ran.",{},0,
                        "Check initial data freshness and hydration. Recorded shifts are observations, not proof of causation.",result["render"]);
            } else result["comparison"]="Server HTML unavailable or over 512 KiB";
        } catch (const std::exception&) { result["comparison"]="Server response not retained"; }
        call("Performance.enable");
        auto metrics=[&] {
            Value out;
            const auto data=call("Performance.getMetrics");
            for (const auto& entry:data["metrics"]) out[field(entry,"name")]=entry["value"];
            return out;
        };
        bool tracking=false;
        try { call("LayerTree.enable"); tracking=true; } catch (const std::exception&) {}
        const auto before=metrics();
        paint_count=0; painted_area=0;
        result["animations"]=evaluate(review::animation);
        wait_events(800);
        const auto after=metrics();
        if (tracking) {
            result["idle_800ms"]["paint_events"]=paint_count;
            result["idle_800ms"]["total_painted_css_px"]=painted_area;
            call("LayerTree.disable");
        }
        for (const auto* name:{"LayoutCount","RecalcStyleCount","TaskDuration"})
            if (after[name].isNumeric() && before[name].isNumeric())
                result["idle_800ms"][name]=after[name].asDouble()-before[name].asDouble();
        const auto& idle=result["idle_800ms"];
        if (paint_count>20 || idle["LayoutCount"].asDouble()>15 || idle["TaskDuration"].asDouble()>.24)
            finding("info","performance.idle_work","Substantial main-thread work continued during an idle sample.",idle);
        for (const auto& animation:result["animations"]) if (animation.isObject() && !animation["properties"].empty()) {
            report.add("info","performance.animation_cost",url.absolute,"An animation changes layout or blur properties.",{},0,
                "Try transform or opacity and compare a trace. Visible bounds estimate the affected area, not exact painted pixels.",animation);
            break;
        }
        auto emulate=[&](const char* name,const char* value){
            Value media;
            media["features"][0]["name"]=name;
            media["features"][0]["value"]=value;
            call("Emulation.setEmulatedMedia",media);
            wait_events(180);
        };
        try {
            emulate("prefers-reduced-motion","reduce");
            result["reduced_motion"]=evaluate(review::animation);
            for (const auto& anim:result["reduced_motion"]) if (anim.isObject() && (anim["loop"].asBool()||anim["duration_ms"].asDouble()>500)) {
                notify("reduced_motion","a11y.reduced_motion","Motion continues with reduced motion enabled.","Disable decorative animation under prefers-reduced-motion.");
                break;
            }
            emulate("forced-colors","active");
            result["forced_colors"]=evaluate(R"JS([...document.querySelectorAll('button,input,select,[role=button]')].slice(0,300)
              .filter(el=>{const s=getComputedStyle(el);return el.getClientRects().length && s.visibility==='visible' &&
                s.color===s.backgroundColor && s.color!=='rgba(0, 0, 0, 0)'}).map(siteAudit.selector).slice(0,20))JS");
            if (result["forced_colors"].isArray()) notify("forced_colors","a11y.forced_colors","Control text matches its background in forced colors.","Check system colors, focus indicators and control borders.");
        } catch (...) { call("Emulation.setEmulatedMedia"); throw; }
        call("Emulation.setEmulatedMedia");
        return result;
    }

    Value check_app_offline(auto& call, auto& navigate, auto& wait_events, const Url& launch) {
        Value row;
        row["start_url"] = launch.absolute;
        Value script;
        script["expression"] = R"JS((async()=>({registered: navigator.serviceWorker ?
          (await navigator.serviceWorker.getRegistrations()).filter(registration=>registration.active).length : 0,
          controlled: Boolean(navigator.serviceWorker?.controller)}))())JS";
        script["returnByValue"] = true;
        script["awaitPromise"] = true;
        const auto browser_check = call("Runtime.evaluate", script);
        const auto& workers = browser_check["result"]["value"];
        if (!workers.isObject()) {
            row["status"] = "service-worker status unavailable";
            return row;
        }
        row["service_worker"] = workers;
        if (!workers["registered"].asUInt()) {
            row["status"] = "no active worker observed";
            return row;
        }
        auto offline = [&](bool enabled) {
            Value network;
            network["offline"] = enabled;
            network["latency"] = 0;
            network["downloadThroughput"] = -1;
            network["uploadThroughput"] = -1;
            call("Network.emulateNetworkConditions", network);
            Value cache;
            cache["cacheDisabled"] = enabled;
            call("Network.setCacheDisabled", cache);
        };
        navigate("about:blank");
        try {
            offline(true);
            navigate(launch.absolute);
            wait_events(100);
            script["expression"] = "({url:location.href,online:navigator.onLine,body:Boolean(document.body?.innerText.trim())})";
            const auto response = call("Runtime.evaluate", script);
            const auto& view = response["result"]["value"];
            row["status"] = view.isObject() && field(view, "url") == launch.absolute &&
                view["online"].isBool() && !view["online"].asBool() && view["body"].asBool() ?
                "launch page rendered offline" : "offline launch not verified";
        } catch (const std::exception& error) {
            row["status"] = "offline launch not verified";
            row["reason"] = error.what();
        }
        offline(false);
        if (row["status"]=="launch page rendered offline") {
            wait_events(900);
            script["expression"]="({online:navigator.onLine,busy:!!document.querySelector('[aria-busy=true],progress:not([value])'),content:!!document.body?.innerText.trim()})";
            row["reconnected"]=call("Runtime.evaluate",script)["result"]["value"];
            if (row["reconnected"]["online"].asBool() && !row["reconnected"]["content"].asBool())
                report.add("info","browser.reconnect_blank",launch.absolute,"Content disappeared after reconnecting.",{},0,
                    "Repeat offline launch and restore connectivity. Keep the offline view until fresh content is ready.",row);
        }
        return row;
    }

    Value check_history(auto& call, auto& evaluate, auto& wait_events, const Url& page, Report& output) {
        Value result;
        const auto initial_history = call("Page.getNavigationHistory");
        const auto index = initial_history["currentIndex"].asUInt();
        const auto& entries = initial_history["entries"];
        if (entries.size() <= index) {
            result["status"] = "unavailable";
            return result;
        }
        // Use an explicitly marked read-only link on a test deployment when available.
        const auto before = evaluate(scenarios::history_state);
        const auto probe = evaluate("document.querySelector('a[data-site-audit-navigation][href]')?.href || ''");
        const auto destination = probe.isString() ? parse_url(probe.asString()) : std::nullopt;
        Value away;
        const auto current = parse_url(field(before, "url"));
        away["url"] = destination && current && destination->origin == current->origin &&
                      destination->absolute != current->absolute && !destination->fragment ?
                      destination->absolute : "about:blank";
        result["visited"] = away["url"];
        const auto navigation = call("Page.navigate", away);
        if (navigation.isMember("errorText")) throw std::runtime_error("Could not leave the page to test Back.");
        wait_events(150);
        bfcache_reasons = {};
        Value back;
        back["entryId"] = entries[index]["id"];
        call("Page.navigateToHistoryEntry", back);
        wait_events(300);
        const auto frame = call("Page.getFrameTree")["frameTree"]["frame"];
        Value world;
        world["frameId"] = frame["id"];
        world["worldName"] = "SiteAuditQuality";
        Value input;
        input["contextId"] = call("Page.createIsolatedWorld", world)["executionContextId"];
        input["expression"] = scenarios::history_state;
        input["returnByValue"] = true;
        const auto response = call("Runtime.evaluate", input);
        const auto& after = response["result"]["value"];
        if (!after.isObject() || field(before, "url") != field(after, "url"))
            throw std::runtime_error("Could not observe the original document after Back.");
        result["restored_from_bfcache"] = after["restored"];
        result["had_saved_scroll"] = before["x"].asDouble() != 0 || before["y"].asDouble() != 0;
        result["controls_observed"] = before["controls"].size();
        result["reasons"] = bfcache_reasons;
        result["scroll_restored"] = std::abs(before["x"].asDouble() - after["x"].asDouble()) <= 3 &&
                                    std::abs(before["y"].asDouble() - after["y"].asDouble()) <= 3;
        result["focus_restored"] = before["focus"] == after["focus"];
        result["control_state_restored"] = before["controls"] == after["controls"];
        if (!result["scroll_restored"].asBool() || !result["control_state_restored"].asBool())
            output.add("warning", "browser.back_state_changed", page.absolute,
                       "Going Back changed the page’s scroll position or form control state.", {}, 0,
                       "Check history restoration and avoid discarding user input when the page loads again.", result);
        if (!bfcache_reasons.empty() || (after["restored"].isBool() && !after["restored"].asBool()))
            output.add("info", "browser.bfcache_ineligible", page.absolute, "The browser reloaded the page on Back.", {}, 0,
                       "Review the browser’s eligibility reasons for this navigation.", result);
        return result;
    }

    Value check_repeats(auto& call, auto& navigate, auto& wait_events, auto& set_cache,
                        const Options& options, const Value& first, bool warm_run) {
        Value result;
        set_cache(!warm_run);
        result["cache"] = warm_run ? "Warm, cache enabled" : "Cold, fresh context then cache bypass";
        std::vector<Value> samples;
        if (!warm_run) samples.push_back(first);
        for (unsigned i = warm_run ? 0 : 1; i < (warm_run ? 3u : std::max(3u,options.repeat)); ++i) {
            navigate("about:blank");
            navigate(url.absolute);
            wait_events(options.browser_wait);
            Value world;
            world["frameId"] = call("Page.getFrameTree")["frameTree"]["frame"]["id"];
            world["worldName"] = "SiteAuditQuality";
            Value input;
            input["contextId"] = call("Page.createIsolatedWorld", world)["executionContextId"];
            input["returnByValue"]=true;
            input["expression"] = review::prepare;
            input["awaitPromise"] = true;
            const auto preparation = call("Runtime.evaluate", input)["result"]["value"];
            if (preparation["overlay_count"].isUInt()) result["overlays_per_repeat"].append(preparation["overlay_count"]);
            input["expression"] = quality_snapshot;
            input["returnByValue"] = true;
            const auto response = call("Runtime.evaluate", input);
            const auto& sample = response["result"]["value"];
            if (!sample.isObject() || (options.focused_retest &&
                (!document_success || field(sample,"page_url")!=url.absolute)))
                throw std::runtime_error("Cold repeat did not measure the requested page.");
            Value metrics;
            for (const auto* key : {"lcp_ms", "ttfb_ms", "cls", "blocking_ms"}) metrics[key] = sample[key];
            samples.push_back(std::move(metrics));
        }
        result["runs"] = static_cast<unsigned>(samples.size());
        for (const auto* metric : {"lcp_ms", "ttfb_ms", "cls", "blocking_ms"}) {
            std::vector<double> values;
            for (const auto& sample : samples)
                if (sample[metric].isNumeric()) values.push_back(sample[metric].asDouble());
            if (values.empty()) continue;
            std::ranges::sort(values);
            auto& row = result["metrics"][metric];
            row["samples"] = static_cast<unsigned>(values.size());
            row["minimum"] = values.front();
            row["maximum"] = values.back();
            if (values.size()>=6) {
                row["median_interval_low"]=values.front();
                row["median_interval_high"]=values.back();
                row["nominal_confidence_percent"]=100*(1-std::ldexp(1.,1-static_cast<int>(values.size())));
            }
            row["median"] = (values[(values.size() - 1) / 2] + values[values.size() / 2]) / 2;
        }
        return result;
    }

    Value check_revisit(auto& navigate, auto& wait_events, auto& set_cache,
                        const Options& options, const Value& assets) {
        Value result;
        set_cache(false);
        navigate("about:blank");
        navigate(url.absolute);
        wait_events(options.browser_wait);
        navigate("about:blank");
        transfers.clear();
        warm = true;
        try {
            navigate(url.absolute);
            wait_events(options.browser_wait);
        } catch (...) {
            warm = false;
            throw;
        }
        warm = false;
        std::map<string, Value> observed;
        for (const auto& [id, request] : transfers) {
            if (!request.status) continue;
            auto& row = observed[request.address];
            const auto cached = request.wire_status == 304 ? "revalidated" : request.service_worker ? "service worker" :
                                request.browser_cache ? "browser cache" : request.bytes ? "network" : "unknown";
            if (!row.isMember("delivery") || (request.bytes && *request.bytes > 0) || request.wire_status == 304)
                row["delivery"] = cached;
            if (request.bytes) row["transfer_bytes"] = row["transfer_bytes"].asUInt64() + *request.bytes;
        }
        Json::UInt64 total = 0;
        result["assets"] = Value(Json::arrayValue);
        for (const auto& cold : assets) {
            const auto address = field(cold, "url");
            auto row = observed.contains(address) ? observed.at(address) : Value(Json::objectValue);
            if (!row.isMember("delivery")) row["delivery"] = "unobserved";
            row["url"] = address;
            row["cold_transfer_bytes"] = cold["cold_transfer_bytes"];
            row["cdn_cache"] = field(cold["headers"], "cf-cache-status");
            if (field(row, "cdn_cache").empty()) row["cdn_cache"] = field(cold["headers"], "cache-status");
            if (field(row, "cdn_cache").empty()) row["cdn_cache"] = field(cold["headers"], "x-cache");
            total += row["transfer_bytes"].asUInt64();
            result["assets"].append(std::move(row));
        }
        result["observed_transfer_bytes"] = total;
        result["assets_sampled"] = result["assets"].size();
        result["status"] = result["assets"].empty() ? "no eligible assets" : "measured";
        return result;
    }

    void check_html(const Value& metadata, const Options& options) {
        if (trim(field(metadata, "title")).empty()) finding("warning", "html.missing_title", "Rendered HTML has no page title.");
        if (!metadata["description"].asBool()) finding("info", "html.missing_description", "Rendered HTML has no meta description.");
        if (field(metadata, "language").empty()) finding("info", "html.missing_lang", "Rendered HTML has no document language.");
        if (metadata["h1"].asInt() == 0) finding("info", "html.missing_h1", "Rendered HTML has no H1.");
        const auto& canonical = metadata["canonical"];
        for (const auto& candidate : canonical) {
            auto target = parse_url(candidate.asString());
            if (target && std::ranges::find(options.preview_origins, target->origin) != options.preview_origins.end()) {
                Value evidence;
                evidence["target"] = target->absolute;
                finding("error", "policy.rendered_preview_canonical", "Rendered canonical points to a configured preview origin.", evidence);
            }
        }
        if (canonical.size() > 1) finding("warning", "html.multiple_canonicals", "Rendered HTML has multiple canonical links.");
        else if (canonical.empty()) finding("info", "html.missing_canonical", "Rendered HTML has no canonical link.");
        else {
            auto target = parse_url(canonical[0].asString());
            auto final_url = parse_url(field(metadata, "url"));
            if (!target || target->fragment) finding("warning", "html.invalid_canonical", "Rendered canonical link is invalid.");
            else if (final_url && target->absolute != final_url->absolute)
                finding("warning", "html.canonical_mismatch", "Rendered canonical points to " + target->absolute);
        }
        for (const auto& robots : metadata["robots"]) {
            auto raw = "," + lower(robots.asString()) + ",";
            size_t start = 1;
            for (size_t end = raw.find(',', start); end != string::npos; end = raw.find(',', start)) {
                auto directive = trim(std::string_view(raw).substr(start, end - start));
                if (directive == "noindex" || directive == "none") {
                    finding("warning", "html.meta_noindex", "Rendered robots meta tag excludes this page from indexing.");
                    if (options.expect_indexable) finding("error", "policy.rendered_noindex", "An expected public page renders a noindex directive.");
                    return;
                }
                start = end + 1;
            }
        }
    }
};
}

namespace {
Value browser_startup_evidence(const string& executable, const char* phase) {
    Value evidence;
    evidence["phase"] = phase;
    evidence["browser_executable"] = executable.substr(executable.find_last_of("/\\") + 1);
    return evidence;
}

string browser_launch_message(const string& executable, const std::exception& error) {
    std::error_code status;
    const auto path = utf8_path(executable);
    if (path.has_parent_path() && !std::filesystem::exists(path, status) && !status)
        return "Chromium executable not found: " + executable.substr(executable.find_last_of("/\\") + 1) + ".";
    return error.what();
}
}

Value browser_startup_probe(const string& executable) {
    auto result = browser_startup_evidence(executable, "Launch");
    std::unique_ptr<DevTools> browser;
    try {
        browser = std::make_unique<DevTools>(executable);
        result["phase"] = "DevTools handshake";
        auto version = browser->command("Browser.getVersion", Value(Json::objectValue), {},
                                        Clock::now() + 5s, [](const Value&) {});
        result["ok"] = true;
        result["product"] = version.get("product", "");
    } catch (const std::exception& error) {
        result["ok"] = false;
        result["message"] = browser ? error.what() : browser_launch_message(executable, error);
        if (browser) browser->capture_startup_evidence(result);
    }
    return result;
}

void run_browser(const Options& options, const std::vector<Url>& urls, const std::set<string>& origins, Report& report) {
    try {
        string axe_source;
        if (options.quality && !options.axe_script.empty()) {
            std::ifstream input(utf8_path(options.axe_script), std::ios::binary | std::ios::ate);
            const auto size = input.tellg();
            if (size <= 0 || size > 4 * 1024 * 1024) throw std::runtime_error("Cannot load the local axe-core script (maximum 4 MiB).");
            axe_source.resize(static_cast<size_t>(size));
            input.seekg(0);
            if (!input.read(axe_source.data(), size)) throw std::runtime_error("Cannot read the local axe-core script.");
        }
        options.step("browser-start");
        // Start processes serially. Each worker exclusively owns one pipe
        // and one disposable profile. Timing and cross-page checks stay serial.
        const size_t width = options.quality ? 1 : std::min<size_t>(options.browser_jobs, urls.size());
        std::vector<std::unique_ptr<DevTools>> workers;
        try {
            for (size_t i = 0; i < width; ++i) workers.push_back(std::make_unique<DevTools>(options.browser));
        } catch (const std::exception& error) {
            auto evidence = browser_startup_evidence(options.browser, "Launch");
            evidence["launch_error"] = error.what();
            report.complete = false;
            report.add("error", "browser.unavailable", report.target, browser_launch_message(options.browser, error), {}, 0,
                       "Test the selected browser in Settings or check the executable passed to --browser.", evidence);
            return;
        }
        auto scan = [&](DevTools& browser, const Options& options, const std::vector<Url>& urls, Report& report) {
        auto ignore = [](const Value&) {};
        auto call = [&](const string& method, Value params = Value(Json::objectValue)) {
            return browser.command(method, std::move(params), {}, Clock::now() + std::chrono::seconds(options.timeout), ignore);
        };
        Value version;
        try {
            version = call("Browser.getVersion");
        } catch (const std::exception& error) {
            auto evidence = browser_startup_evidence(options.browser, "DevTools handshake");
            browser.capture_startup_evidence(evidence);
            report.complete = false;
            report.add("error", "browser.unavailable", report.target, error.what(), {}, 0,
                       "Check Technical evidence for browser startup details. Select another Chromium executable in Settings if the error recurs.", evidence);
            return;
        }
        size_t completed = 0;
        for (const auto& url : urls) {
            options.step("browser", url.absolute, completed, urls.size());
            bool cleanup_failed=false;
            auto visit=[&](Report& output,const Value& trial) {
                Value context;
                auto close=[&] {
                    if (!context["browserContextId"].isString()) return;
                    try { call("Target.disposeBrowserContext",context); }
                    catch (...) { cleanup_failed=true; }
                };
                try {
                    Value target;
                    target["url"] = "about:blank";
                    // Set policy on a fresh context before any untrusted navigation. A
                    // rejected policy must fail the scan, never fall back to the default profile.
                    Value isolated;
                    isolated["disposeOnDetach"] = true;
                    context["browserContextId"] = call("Target.createBrowserContext", isolated)["browserContextId"];
                    const auto& id = context["browserContextId"];
                    if (!id.isString() || id.asString().empty())
                        throw std::runtime_error("Chromium did not create an isolated browser context.");
                    Value downloads = context;
                    downloads["behavior"] = "deny";
                    call("Browser.setDownloadBehavior", downloads);
                    Value permissions = context;
                    permissions["permissions"] = Value(Json::arrayValue);
                    call("Browser.grantPermissions", permissions);
                    target["browserContextId"] = id;
                    target["targetId"] = call("Target.createTarget", target)["targetId"];
                    Value attach;
                    attach["targetId"] = target["targetId"];
                    attach["flatten"] = true;
                    string session = call("Target.attachToTarget", attach)["sessionId"].asString();
                    auto result=PageAudit(url,output,origins).scan(browser,session,options,axe_source,trial);
                    if (options.test_journeys && trial.isObject() && trial["kind"]=="journey" && result.isObject()) {
                        // Closing the disposable context also closes the foreground blank tab.
                        try {
                            Value front;
                            front["browserContextId"]=id;
                            front["url"]="about:blank";
                            front["background"]=false;
                            call("Target.createTarget",front);
                            auto run=[&](const string& method,Value params=Value(Json::objectValue)){
                                return browser.command(method,std::move(params),session,Clock::now()+std::chrono::seconds(3),ignore);
                            };
                            auto sample=[&]{
                                Value query,observation;
                                query["expression"]="({hidden:document.hidden,requests:performance.getEntriesByType('resource').length})";
                                query["returnByValue"]=true;
                                observation=run("Runtime.evaluate",query)["result"]["value"];
                                const auto metrics=run("Performance.getMetrics");
                                for (const auto& metric:metrics["metrics"])
                                    if (metric["name"]=="TaskDuration") observation["task"]=metric["value"];
                                return observation;
                            };
                            run("Performance.enable");
                            const auto a=sample();
                            if (a["hidden"].asBool() && a["task"].isNumeric()) {
                                std::this_thread::sleep_for(std::chrono::seconds(2));
                                const auto b=sample();
                                if (b["hidden"].asBool() && b["task"].asDouble()>=a["task"].asDouble()) {
                                    auto& bg=result["background"];
                                    bg["task_ms"]=(b["task"].asDouble()-a["task"].asDouble())*1000;
                                    bg["requests"]=std::max(0,b["requests"].asInt()-a["requests"].asInt());
                                    result.removeMember("missing_hook");
                                }
                            }
                        } catch (const std::exception&) { /* Some engines do not support foreground targets. */ }
                    }
                    close();
                    return result;
                } catch (...) {close();throw;}
            };
            try {
                auto result=visit(report,Value());
                result["browser"]=version["product"];
                if (options.test_journeys && !completed && result["html"].asBool()) {
                    for (const string mode:{"journey","reject","accept"}) {
                        if (cleanup_failed) break;
                        options.step("journeys",url.absolute);
                        Value trial;
                        trial["kind"]=mode;
                        Report isolated;
                        try {
                            const auto data=visit(isolated,trial);
                            if (data["missing_hook"].asBool()) continue;
                            result["journeys"][mode]=data;
                            const auto& toggle=data["toggle"];
                            auto note=[&](const char* code,const char* message,const char* fix){
                                report.add("info",code,url.absolute,message,{},0,fix,data);
                            };
                            if (data["background"]["task_ms"].asDouble()>250)
                                note("performance.background_work","A hidden tab spent over 250 ms on tasks in a two-second sample.","Repeat with a longer trace. Pause decorative work and unnecessary polling on visibilitychange.");
                            if (toggle["ignored"].asBool()) note("browser.first_click","An early click had no effect but a later click worked.","Attach the handler earlier or disable the control until it is ready.");
                            if (toggle["double_click_left_open"].asBool()) note("browser.toggle_state","Two rapid activations left the toggle open.","Check animation cancellation and synchronize aria-expanded with the displayed state.");
                            if (toggle["scroll_locked"].asBool() && !toggle["double_click_left_open"].asBool()) note("layout.scroll_lock","Scrolling was locked after closing a test control.","Inspect overflow styles and restore the original scroll state.");
                            if (toggle["last_five_ms"].asDouble()>toggle["first_five_ms"].asDouble()+100) note("performance.long_session","The final five interactions were slower than the first five.","Check retained elements and repeated subscriptions over twenty cycles.");
                            if (data["search"]["stale"].asBool() && !data["search"]["busy"].asBool()) note("browser.search_stale","The displayed query disagreed with the last input.","Abort stale requests and check the response against the active query.");
                            if (data["search"].isObject() && !data["search"]["empty_message"].asBool() && !data["search"]["busy"].asBool()) note("browser.search_empty","No text appeared in the empty results region.","Provide a visible no-results message and a reset action.");
                            if (data["search"].isObject() && !data["search"]["live_region"].asBool()) note("a11y.search_update","No live status region found for dynamic search.","Check announcements with a screen reader and announce the result count.");
                            for (const auto& issue:isolated.findings)
                                if (issue.severity=="error" && issue.code!="browser.request_failed")
                                    report.add(issue.severity,issue.code,issue.url,issue.message,{},0,issue.fix,issue.evidence);
                            if (data["banner_returned"].asBool()) note("privacy.preference_reset","The consent choice appeared again on reload.","Check persistence of the selected preference and its scope.");
                            if (mode=="reject" && data["dismissed"].asBool() && !data["after"].empty())
                                note("privacy.review_requests","Known analytics hosts appeared during the rejection visit.","Inspect the request payload and consent state. A hostname alone cannot establish tracking.");
                        } catch (const std::exception&) {
                            report.complete=false;
                            report.incomplete_urls.insert(url.absolute);
                            result["journeys"][mode]["status"]="incomplete";
                            report.add("warning","scenario.incomplete",url.absolute,"A marked test journey did not finish.",{},0,"Check the staging hooks and navigation behavior.",trial);
                        }
                    }
                }
                const auto& staged=std::as_const(result)["journeys"];
                if (options.test_journeys && !completed && !staged["journey"]["toggle"].isObject() &&
                    !staged["journey"]["search"].isObject() && !staged.isMember("accept") && !staged.isMember("reject"))
                    report.add("info","scenario.no_hooks",url.absolute,"No marked staging controls were available.",{},0,
                        "Mark a visible toggle, search field or consent buttons on the first browser page, or turn off staging interactions.");
                if (options.experiments && !completed && !cleanup_failed && result["html"].asBool()) {
                    if (!result["performance_detail"].isObject()) result["performance_detail"]=Value(Json::objectValue);
                    auto& tests=result["performance_detail"]["tests"];
                    result["experiments"]=Value(Json::arrayValue);
                    size_t progress=0;
                    unsigned planned=std::min(90u,tests.size()*6);
                    if (tests.isArray()) for (const auto& test:tests) {
                        if (cleanup_failed || progress+6>90) break;
                        Value pairs(Json::arrayValue);
                        unsigned rounds=3;
                        for (unsigned round=0;round<rounds && !cleanup_failed && progress<90;++round) {
                            Value pair;
                            for (unsigned side=0;side<2 && !cleanup_failed;++side) {
                                const bool modified=(side+round)%2;
                                Value trial=test;
                                if (!modified) trial["kind"]="control";
                                trial["capture"]=round==0;
                                const auto name=modified?"variant":"control";
                                options.step("experiment",field(test,"name")+(modified?" / modified":" / original"),progress++,planned);
                                Report isolated;
                                try {pair[name]=visit(isolated,trial);}
                                catch (const std::exception&) {pair[name]["failed"]=true;}
                            }
                            pairs.append(pair);
                            if (round==2 && planned+4<=90 && experiments::noisy(test,pairs)) {rounds=5;planned+=4;}
                            if (pair["control"]["failed"].asBool()||pair["variant"]["failed"].asBool()) break;
                        }
                        result["experiments"].append(experiments::summarize(test,pairs));
                    }
                }
                report.browsers.append(result);
            } catch (const std::exception& error) {
                report.complete = false;
                report.add("error", "browser.scan_failed", url.absolute, error.what());
            }
            if (cleanup_failed) {
                report.complete=false;
                report.add("error","browser.cleanup_failed",url.absolute,"Could not dispose of a browser context.");
                break;
            }
            options.step("browser", {}, ++completed, urls.size());
        }
        };
        if (width == 1) scan(*workers.front(), options, urls, report);
        else if (width > 1) {
            Options quiet = options;
            quiet.progress = {};
            for (size_t first = 0; first < urls.size(); first += width) {
                std::vector<std::future<Report>> batch;
                const auto n = std::min(width, urls.size() - first);
                options.step("browser", urls[first].absolute, first, urls.size());
                for (size_t i = 0; i < n; ++i) {
                    batch.emplace_back(std::async(std::launch::async, [&, i, first] {
                        Report local;
                        local.target = urls[first+i].absolute;
                        scan(*workers[i], quiet, {urls[first+i]}, local);
                        return local;
                    }));
                }
                bool stop = false;
                for (auto& job : batch) {
                    auto local = job.get();
                    report.complete &= local.complete;
                    for (auto& issue : local.findings) {
                        stop |= issue.code == "browser.cleanup_failed" || issue.code == "browser.unavailable";
                        report.findings.push_back(std::move(issue));
                    }
                    report.incomplete_urls.insert(local.incomplete_urls.begin(), local.incomplete_urls.end());
                    for (auto& page : local.browsers) report.browsers.append(std::move(page));
                }
                options.step("browser", {}, first+n, urls.size());
                if (stop) break;
            }
        }
        std::vector<std::pair<string, std::set<unsigned>>> sketches;
        for (auto& page : report.browsers) {
            Value sketch;
            page.removeMember("content_sketch", &sketch);
            const auto address = field(page, "url");
            if (sketch.empty() || address.empty()) continue;
            std::set<unsigned> current;
            for (const auto& value : sketch) current.insert(value.asUInt());
            for (const auto& [other, prior] : sketches) {
                if (other == address) continue;
                unsigned shared = 0;
                for (auto value : prior) shared += current.contains(value);
                const auto overlap = 100 * shared / std::max(current.size(), prior.size());
                if (overlap < 85) continue;
                Value evidence;
                evidence["similar_page"] = other;
                evidence["sample_overlap_percent"] = static_cast<unsigned>(overlap);
                report.add("info", "seo.similar_content", address, "Main content closely resembles another page.", {}, 0,
                           "Compare the pages and confirm each has a distinct purpose before consolidating.", evidence);
                break;
            }
            sketches.emplace_back(address, std::move(current));
        }
        for (const string key:{"title","description_text"}) {
            std::map<string,std::set<string>> by_text;
            for (const auto& page:report.browsers) {
                if (!page["html"].asBool() || !page[key].isString()) continue;
                auto text=lower(trim(page[key].asString()));
                if (text.empty() || text.size()>=2048) continue;
                const auto address=field(page,"url");
                if (!address.empty()) by_text[text].insert(address);
            }
            for (const auto& [text,pages]:by_text) if (pages.size()>1) {
                Value evidence;
                evidence["sample"]=text;
                evidence["pages"]=static_cast<unsigned>(pages.size());
                for (const auto& page:pages)
                    report.add("info",key=="title"?"seo.duplicate_title":"seo.duplicate_description",page,
                        key=="title"?"Rendered pages share a title.":"Rendered pages share a meta description.",{},0,
                        "Check canonical variants first. Give distinct indexable pages unique summaries.",evidence);
            }
        }
    } catch (const std::exception& error) {
        report.complete = false;
        report.add("error", "browser.unavailable", report.target, error.what(), {}, 0,
                   "Pass the Chrome or Chromium executable with --browser and check that headless mode works on this computer.");
    }
}
