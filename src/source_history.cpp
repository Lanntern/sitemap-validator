#include "audit.hpp"
#include "child_environment.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <csignal>
#include "win_process.hpp"
#include <stdexcept>
#ifndef _WIN32
#include <fcntl.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

#endif

namespace {
string git(const string& repo, std::vector<string> args) {
    args.insert(args.begin(), {"git", "-C", repo, "--literal-pathspecs", "--no-pager"});
#ifdef _WIN32
    std::vector<std::wstring> command;
    for (const auto& arg : args) command.push_back(win::wide(arg));
    auto [read_end, write_end] = win::pipe(false);
    auto nil = win::file(L"NUL", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
    auto process = win::Process::launch(command, nil, write_end, nil);
    write_end.reset();
    string output;
    char buffer[8192];
    for (;;) {
        DWORD count;
        if (!ReadFile(read_end.get(), buffer, sizeof(buffer), &count, nullptr)) {
            if (GetLastError() == ERROR_BROKEN_PIPE) break;
            win::fail("Cannot read Git output");
        }
        if (!count) break;
        if (output.size() + count > 64 * 1024 * 1024) throw std::runtime_error("Git output exceeded 64 MiB");
        output.append(buffer, count);
    }
    if (process.wait() != 0) throw std::runtime_error("git " + args[5] + " failed in " + repo);
    return output;
#else
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    int handles[2];
    if (pipe(handles) != 0) throw std::runtime_error("Cannot create Git output pipe");
    struct Fd {
        int fd;
        ~Fd() { if (fd >= 0) close(fd); }
    } reader{handles[0]}, writer{handles[1]};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) throw std::runtime_error("Cannot initialize Git process");
    struct Actions {
        posix_spawn_file_actions_t& value;
        ~Actions() { posix_spawn_file_actions_destroy(&value); }
    } cleanup{actions};

    posix_spawn_file_actions_addclose(&actions, reader.fd);
    posix_spawn_file_actions_adddup2(&actions, writer.fd, STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, writer.fd);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    pid_t pid;
    auto environment = child_environment();
    if (auto result = posix_spawnp(&pid, "git", &actions, nullptr, argv.data(), environment.data()); result != 0)
        throw std::runtime_error("Cannot start Git: " + string(std::strerror(result)));
    close(writer.fd);
    writer.fd = -1;
    struct Child {
        pid_t pid;
        bool reaped = false;
        int wait() {
            int status;
            pid_t result;
            do result = waitpid(pid, &status, 0); while (result < 0 && errno == EINTR);
            reaped = true;
            return result == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        ~Child() { if (!reaped) { kill(pid, SIGKILL); wait(); } }
    } child{pid};
    string output;
    char buffer[8192];
    for (;;) {
        auto count = read(reader.fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw std::runtime_error("Cannot read Git output");
        if (count == 0) break;
        if (output.size() + static_cast<size_t>(count) > 64 * 1024 * 1024)
            throw std::runtime_error("Git output exceeded 64 MiB for " + args[5]);
        output.append(buffer, static_cast<size_t>(count));
    }
    if (child.wait() != 0) throw std::runtime_error("git " + args[5] + " failed in " + repo);
    return output;
#endif
}

void nul_fields(std::string_view input, auto&& use) {
    while (!input.empty()) {
        auto end = input.find('\0');
        use(input.substr(0, end));
        if (end == input.npos) break;
        input.remove_prefix(end + 1);
    }
}
}

SourceHistory load_sources(const Options& options, const Url& root) {
    SourceHistory result;
    for (const auto& raw : options.changed_routes) {
        auto url = parse_url(raw, root.origin + "/");
        if (!url || url->fragment) throw std::runtime_error("Invalid --changed URL: " + raw);
        result.changed_routes.insert(url->absolute);
    }
    if (options.source_map.empty()) return result;
    auto manifest = read_json(utf8_path(options.source_map));
    if (!manifest.isObject() || !manifest["routes"].isObject())
        throw std::runtime_error("Source map expects an object containing a routes object");
    std::set<string> paths;
    const auto& routes = manifest["routes"];
    for (const auto& name : routes.getMemberNames()) {
        auto url = parse_url(name, root.origin + "/");
        if (!url || url->fragment || !routes[name].isArray() || routes[name].empty())
            throw std::runtime_error("Source map route needs a URL and at least one source path: " + name);
        auto [target, added] = result.routes.try_emplace(url->absolute);
        if (!added) throw std::runtime_error("Duplicate normalized route in the source map: " + name);
        std::set<string> unique;
        for (const auto& entry : routes[name]) {
            if (!entry.isString()) throw std::runtime_error("Source map paths must be strings");
            auto raw = entry.asString();
            auto path = utf8_path(raw).lexically_normal();
            auto spelling = path.generic_u8string();
            string normalized(spelling.begin(), spelling.end());
            if (raw.empty() || raw.find_first_of("\r\n") != string::npos || raw.find('\0') != string::npos ||
                path.is_absolute() || normalized == "." || normalized == ".." ||
                normalized.starts_with("../") || normalized.ends_with('/'))
                throw std::runtime_error("Expected a repository-relative file path in the source map: " + raw);
            paths.insert(normalized);
            if (unique.insert(normalized).second) target->second.push_back(normalized);
        }
    }
    auto repo = trim(git(options.source_repo, {"rev-parse", "--show-toplevel"}));
    string base;
    if (!options.changed_since.empty()) {
        base = trim(git(repo, {"rev-parse", "--verify", "--end-of-options", options.changed_since + "^{commit}"}));
    }
    std::set<string> changed;
    auto first = paths.begin();
    while (first != paths.end()) {
        std::vector<string> batch;
        for (; first != paths.end() && batch.size() < 128; ++first) batch.push_back(*first);
        auto call = [&](std::vector<string> args) {
            args.push_back("--");
            args.insert(args.end(), batch.begin(), batch.end());
            return git(repo, std::move(args));
        };
        std::set<string> tracked;
        auto tracked_files = call({"ls-files", "--cached", "-z"});
        nul_fields(tracked_files, [&](std::string_view path) { tracked.emplace(path); });
        auto history = call({"log", "--no-show-signature", "--format=%x00site-audit-date:%cI", "--name-only",
                             "--no-renames", "-z", "HEAD"});
        string stamp;
        nul_fields(history, [&](std::string_view field) {
            if (field.starts_with("site-audit-date:")) stamp = field.substr(16);
            else {
                if (field.starts_with('\n')) field.remove_prefix(1);
                if (!field.empty() && !stamp.empty() && tracked.contains(string(field)))
                    result.last_commit.try_emplace(string(field), stamp);
            }
        });
        auto dirty = call({"diff", "--no-ext-diff", "--no-renames", "--name-only", "-z", "HEAD"});
        auto untracked = call({"ls-files", "--others", "--exclude-standard", "-z"});
        nul_fields(dirty, [&](std::string_view path) { result.working_tree_changes.emplace(path); });
        nul_fields(untracked, [&](std::string_view path) { result.working_tree_changes.emplace(path); });
        if (!base.empty()) {
            auto diff = call({"diff", "--no-ext-diff", "--no-renames", "--name-only", "-z", base});
            nul_fields(diff, [&](std::string_view path) { changed.emplace(path); });
        }
    }
    if (!base.empty()) {
        changed.insert(result.working_tree_changes.begin(), result.working_tree_changes.end());
        for (const auto& [route, files] : result.routes) {
            if (std::ranges::any_of(files, [&](const auto& file) { return changed.contains(file); }))
                result.changed_routes.insert(route);
        }
    }
    return result;
}
