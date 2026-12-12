#include "audit.hpp"
#include "child_environment.hpp"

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
            L"--enable-automation", L"--remote-debugging-pipe",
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
        auto environment = child_environment();
        check(posix_spawnp(&pid, executable.c_str(), &actions, &attrs, argv.data(), environment.data()));
        child.pid = pid;
        // Only the child should hold the peer ends.
        close_peer();
        if (fcntl(outbound.second.get(), F_SETFL, O_NONBLOCK) < 0) throw std::runtime_error("Cannot configure browser pipe");
#endif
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
            auto separator = buffer.find('\0');
            if (separator != string::npos) {
                Value message;
                string errors;
                if (!reader->parse(buffer.data(), buffer.data() + separator, &message, &errors))
                    throw std::runtime_error("Invalid DevTools protocol response");
                buffer.erase(0, separator + 1);
                return message;
            }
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
                return (*message)["result"];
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
  return {url: location.href, content_type: d.contentType, html, title: d.title,
    canonical, robots, h1: d.querySelectorAll('h1').length, language: d.documentElement?.lang || '',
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
  observe('largest-contentful-paint', e => state.lcp_ms = e.startTime);
  if (observe('layout-shift', e => {
    if (e.hadRecentInput) return;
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

constexpr auto quality_snapshot = R"JS((() => {
  const state = globalThis.__siteAuditVitals;
  if (state) for (const [observer, record] of state.observers) observer.takeRecords().forEach(record);
  const nav = performance.getEntriesByType('navigation')[0];
  return {lcp_ms: state?.lcp_ms ?? null, cls: state?.cls ?? null, blocking_ms: state?.blocking_ms ?? null,
    ttfb_ms: nav ? nav.responseStart - nav.startTime : null,
    page_origin: location.origin, language: document.documentElement.lang,
    text: (document.body?.innerText || '').slice(0, 180000)};
})())JS";

constexpr auto axe_audit = R"JS((async () => {
  const result = await axe.run();
  const summarize = items => items.map(rule => ({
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
    std::set<std::pair<string, string>> seen;
    std::map<string, string> requests;
    unsigned emitted = 0;
    bool limited = false, started = false, loaded = false;
    bool xml = false, inline_csp = false;
    string frame_id;
    bool inspect_quality = false;
    std::map<string, Value> quality_assets;

public:
    PageAudit(const Url& url, Report& report) : url(url), report(report) {}
    void finding(string severity, string code, string message, Value evidence = Value(Json::objectValue)) {
        if (message.size() > 2000) {
            message.resize(2000);
            message += " [truncated]";
        }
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
        if (!started) return;
        auto name = field(event, "method");
        const auto& params = event["params"];
        if (name == "Page.loadEventFired") {
            loaded = true;
        } else if (name == "Network.requestWillBeSent") {
            if (requests.size() < 10'000) requests[field(params, "requestId")] = field(params["request"], "url");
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
                                key == "etag" || key == "last-modified" || key == "vary")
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
                finding("warning", "browser.http_error", "HTTP " + std::to_string(status) + " " + field(response, "url"), evidence);
            }
            if (field(params, "type") == "Document" && (frame_id.empty() || field(params, "frameId") == frame_id)) {
                auto mime = lower(field(response, "mimeType"));
                xml = mime == "application/xml" || mime == "text/xml";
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
            finding("warning", csp ? "browser.csp" : "browser.log", message, evidence);
        }
    }

    Value scan(DevTools& cdp, const string& session, const Options& options, const string& axe_source) {
        inspect_quality = options.quality;
        auto deadline = Clock::now() + std::chrono::seconds(options.timeout);
        auto handle = [&](const Value& message) {
            if (field(message, "sessionId") == session) event(message);
        };
        auto call = [&](const string& method, Value params = Value(Json::objectValue)) {
            return cdp.command(method, std::move(params), session, deadline, handle);
        };
        for (const auto* domain : {"Page.enable", "Runtime.enable", "Log.enable", "Network.enable"}) call(domain);
        frame_id = field(call("Page.getFrameTree")["frameTree"]["frame"], "id");
        if (options.quality) {
            Value observer;
            observer["source"] = quality_observer;
            observer["worldName"] = "SiteAuditQuality";
            call("Page.addScriptToEvaluateOnNewDocument", observer);
            Value cache;
            cache["cacheDisabled"] = true;
            call("Network.setCacheDisabled", cache);
        }
        Value navigate;
        navigate["url"] = url.absolute;
        started = true;
        auto nav = call("Page.navigate", navigate);
        if (nav.isMember("errorText")) throw std::runtime_error(nav["errorText"].asString());
        while (!loaded) {
            auto message = cdp.receive(deadline);
            if (!message) throw std::runtime_error("Timed out waiting for the page load event");
            handle(*message);
        }
        auto settle = std::min(deadline, Clock::now() + std::chrono::milliseconds(options.browser_wait));
        while (Clock::now() < settle) {
            auto message = cdp.receive(settle);
            if (!message) break;
            handle(*message);
        }
        Value evaluation;
        evaluation["expression"] = inspection;
        evaluation["returnByValue"] = true;
        auto state = call("Runtime.evaluate", evaluation);
        if (state.isMember("exceptionDetails") || !state["result"]["value"].isObject())
            throw std::runtime_error("Browser DOM inspection did not return a result");
        auto metadata = state["result"]["value"];
        if (inline_csp && xml) {
            finding("warning", "browser.xml_viewer_csp",
                    "An inline-style CSP violation occurred while displaying XML. Chromium’s built-in XML tree may be affected.");
        }
        if (metadata["html"].asBool()) {
            check_html(metadata, options);
            if (options.quality) {
                options.step("quality", url.absolute);
                auto assets = Value(Json::arrayValue);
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
                    vitals = evaluate(quality_snapshot);
                    if (!axe_source.empty()) {
                        options.step("accessibility", url.absolute);
                        evaluate(axe_source);
                        accessibility = evaluate(axe_audit, true);
                    }
                } catch (const std::exception& error) {
                    report.add("warning", "quality.browser_incomplete", url.absolute, error.what(), {}, 0,
                               "Retry with a longer browser timeout and check whether the page finishes loading.");
                }
                metadata["quality"] = audit_quality(options, url, vitals, assets, accessibility, report);
            }
        }
        metadata["findings"] = emitted;
        metadata["requested_url"] = url.absolute;
        return metadata;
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

void run_browser(const Options& options, const std::vector<Url>& urls, Report& report) {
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
        DevTools browser(options.browser);
        auto ignore = [](const Value&) {};
        auto call = [&](const string& method, Value params = Value(Json::objectValue)) {
            return browser.command(method, std::move(params), {}, Clock::now() + std::chrono::seconds(options.timeout), ignore);
        };
        Value version;
        try {
            version = call("Browser.getVersion");
        } catch (const std::exception& error) {
            Value evidence;
            auto log = browser.startup_log();
            if (!log.empty()) evidence["stderr_tail"] = log;
            report.complete = false;
            report.add("error", "browser.unavailable", report.target, error.what(), {}, 0,
                       "Check the selected Chromium executable and the browser startup evidence.", evidence);
            return;
        }
        size_t completed = 0;
        for (const auto& url : urls) {
            options.step("browser", url.absolute, completed, urls.size());
            Value close;
            try {
                Value target;
                target["url"] = "about:blank";
                target["targetId"] = call("Target.createTarget", target)["targetId"];
                close["targetId"] = target["targetId"];
                Value attach;
                attach["targetId"] = target["targetId"];
                attach["flatten"] = true;
                string session = call("Target.attachToTarget", attach)["sessionId"].asString();
                auto result = PageAudit(url, report).scan(browser, session, options, axe_source);
                result["browser"] = version["product"];
                report.browsers.append(result);
            } catch (const std::exception& error) {
                report.complete = false;
                report.add("error", "browser.scan_failed", url.absolute, error.what());
            }
            if (!close.isNull()) call("Target.closeTarget", close);
            options.step("browser", {}, ++completed, urls.size());
        }
    } catch (const std::exception& error) {
        report.complete = false;
        report.add("error", "browser.unavailable", report.target, error.what(), {}, 0,
                   "Pass the Chrome or Chromium executable with --browser and check that headless mode works on this computer.");
    }
}
