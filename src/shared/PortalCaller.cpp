#include "PortalCaller.hpp"
#include "../helpers/Log.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <iomanip>
#include <map>
#include <poll.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// Joins the PID with its start time because PIDs are reused.
static std::string programName(const std::string& pid) {
    std::ifstream     file("/proc/" + pid + "/stat");
    std::stringstream text;
    text << file.rdbuf();
    // The command in field 2 can hold spaces and parentheses.
    const auto stat = text.str();
    const auto end  = stat.rfind(')');
    if (end == std::string::npos)
        return "";
    std::istringstream fields(stat.substr(end + 1));
    std::string        start;
    for (int field = 3; field <= 22; ++field)
        fields >> start;
    return fields ? std::format("program:{}:{}", pid, start) : "";
}

bool programRuns(const std::string& program) {
    const auto first = program.find(':');
    const auto last  = program.rfind(':');
    return first != last && programName(program.substr(first + 1, last - first - 1)) == program;
}

static std::string pidOf(int pidfd) {
    std::ifstream file(std::format("/proc/self/fdinfo/{}", pidfd));
    for (std::string line; std::getline(file, line);) {
        if (line.starts_with("Pid:"))
            return line.substr(line.find_first_not_of(" \t", 4));
    }
    return "";
}

static std::map<std::string, std::string> readKeys(std::istream& file) {
    std::map<std::string, std::string> keys;
    std::string                        group;
    for (std::string line; std::getline(file, line);) {
        if (line.starts_with('[')) {
            group = line;
            continue;
        }
        const auto equals = line.find('=');
        if (equals != std::string::npos)
            keys.emplace(group + line.substr(0, equals), line.substr(equals + 1));
    }
    return keys;
}

static bool handlesWebLinks(std::map<std::string, std::string>& keys) {
    const auto types = ";" + keys["[Desktop Entry]MimeType"] + ";";
    return types.contains(";x-scheme-handler/http;") || types.contains(";x-scheme-handler/https;");
}

static bool opensWebLinks(const std::string& appPath) {
    // Without its installed desktop files an app cannot be told from a browser.
    if (appPath.empty())
        return true;
    try {
        const auto APPLICATIONS = std::filesystem::path(appPath).parent_path() / "export/share/applications";
        if (!std::filesystem::exists(APPLICATIONS))
            return false;
        for (const auto& entry : std::filesystem::directory_iterator(APPLICATIONS)) {
            if (entry.path().extension() != ".desktop")
                continue;
            std::ifstream file(entry.path());
            if (!file)
                return true;
            auto keys = readKeys(file);
            if (handlesWebLinks(keys))
                return true;
        }
        return false;
    } catch (const std::filesystem::filesystem_error&) { return true; }
}

static std::vector<std::filesystem::path> searchPath(const char* name, const std::string& always) {
    const char*                        value = getenv(name);
    std::istringstream                 list((value ? std::string{value} + ":" : "") + always);
    std::vector<std::filesystem::path> dirs;
    for (std::string dir; std::getline(list, dir, ':');) {
        if (dir.starts_with('/') && !std::ranges::contains(dirs, std::filesystem::path{dir}))
            dirs.emplace_back(dir);
    }
    return dirs;
}

// The file a desktop entry starts, with links followed.
static std::filesystem::path startedFile(const std::string& exec) {
    std::istringstream words(exec);
    std::string        word;
    while (words >> std::quoted(word) && (word == "env" || word == "/usr/bin/env" || word.contains('='))) {}
    std::error_code ec;
    if (word.contains('/'))
        return std::filesystem::canonical(word, ec);
    for (const auto& dir : searchPath("PATH", "/usr/local/bin:/usr/bin")) {
        if (auto file = std::filesystem::canonical(dir / word, ec); !ec && !word.empty())
            return file;
    }
    return {};
}

// Whether a desktop entry's file starts the running program, directly or as its launcher.
static bool startsProgram(const std::filesystem::path& file, const std::filesystem::path& program, const std::filesystem::path& script) {
    if (file.empty())
        return false;
    if (file == program || file == script)
        return true;
    // Programs in a directory of their own have a launcher there, or one elsewhere that names it.
    const auto DIR  = program.parent_path();
    const auto NAME = DIR.filename();
    if (NAME.empty() || NAME == "bin" || NAME == "sbin" || NAME == "lib" || NAME == "lib64")
        return false;
    if (file.parent_path() == DIR)
        return true;
    std::error_code ec;
    if (const auto SIZE = std::filesystem::file_size(file, ec); ec || SIZE > (1 << 20))
        return false;
    std::ifstream     launcher(file, std::ios::binary);
    std::stringstream text;
    text << launcher.rdbuf();
    return text.str().contains(DIR.string() + "/");
}

// Whether an installed desktop entry for web links belongs to this unsandboxed program.
static bool hostOpensWebLinks(const std::string& pid, const std::string& appID) {
    std::error_code ec;
    auto            exe = std::filesystem::read_symlink("/proc/" + pid + "/exe", ec).string();
    // An update replaces the files of a running program.
    static constexpr std::string_view DELETED = " (deleted)";
    if (exe.ends_with(DELETED))
        exe.resize(exe.size() - DELETED.size());
    // An interpreter's first argument is the program it runs.
    std::ifstream arguments("/proc/" + pid + "/cmdline");
    std::string   script;
    std::getline(arguments, script, '\0');
    script.clear();
    std::getline(arguments, script, '\0');
    const auto  SCRIPT = script.starts_with('/') ? std::filesystem::canonical(script, ec) : std::filesystem::path{};

    const char* home     = getenv("HOME");
    const char* dataHome = getenv("XDG_DATA_HOME");
    auto        dirs     = searchPath("XDG_DATA_DIRS", "/usr/local/share:/usr/share");
    if (dataHome && dataHome[0] == '/')
        dirs.emplace_back(dataHome);
    else if (home)
        dirs.emplace_back(std::string{home} + "/.local/share");
    for (const auto& dir : dirs) {
        const auto OPTIONS = std::filesystem::directory_options::skip_permission_denied;
        for (auto it = std::filesystem::recursive_directory_iterator(dir / "applications", OPTIONS, ec); !ec && it != std::filesystem::recursive_directory_iterator{};
             it.increment(ec)) {
            if (it->path().extension() != ".desktop")
                continue;
            std::ifstream file(it->path());
            auto          keys = readKeys(file);
            if (handlesWebLinks(keys) && (it->path().stem() == appID || startsProgram(startedFile(keys["[Desktop Entry]Exec"]), exe, SCRIPT)))
                return true;
        }
    }
    return false;
}

SPortalCaller identifyCaller(sdbus::IConnection& connection, const std::string& sessionHandle, const std::string& appID) {
    // The frontend names sessions .../session/<sender>/<token>, with ":1.42" written as "1_42".
    static constexpr std::string_view PREFIX = "/org/freedesktop/portal/desktop/session/";
    if (!sessionHandle.starts_with(PREFIX))
        return {};
    auto sender = ":" + sessionHandle.substr(PREFIX.size(), sessionHandle.find('/', PREFIX.size()) - PREFIX.size());
    std::ranges::replace(sender, '_', '.');

    try {
        std::map<std::string, sdbus::Variant> credentials;
        auto                                  bus = sdbus::createProxy(connection, sdbus::ServiceName{"org.freedesktop.DBus"}, sdbus::ObjectPath{"/org/freedesktop/DBus"});
        bus->callMethod("GetConnectionCredentials").onInterface("org.freedesktop.DBus").withArguments(sender).storeResultsTo(credentials);
        const auto pidfd = credentials.at("ProcessFD").get<sdbus::UnixFd>();
        const auto pid   = pidOf(pidfd.get());
        if (pid.empty() || pid == "0" || pid == "-1")
            return {};

        SPortalCaller caller{.program = programName(pid)};
        const auto    INFO = "/proc/" + pid + "/root/.flatpak-info";
        struct stat   st{};
        if (lstat(INFO.c_str(), &st) == 0) {
            if (!S_ISREG(st.st_mode))
                return {};
            std::ifstream file(INFO);
            auto          keys   = readKeys(file);
            caller.sandbox       = keys["[Application]name"];
            caller.opensWebLinks = opensWebLinks(keys["[Instance]app-path"]);
            if (caller.sandbox.empty())
                return {};
        } else if (errno == ENOENT)
            caller.opensWebLinks = hostOpensWebLinks(pid, appID);
        else
            return {};

        pollfd exited{pidfd.get(), POLLIN, 0};
        return caller.program.empty() || poll(&exited, 1, 0) != 0 ? SPortalCaller{} : caller;
    } catch (const std::exception& e) {
        Debug::log(LOG, "[core] the program behind {} is unknown: {}", sender, e.what());
        return {};
    }
}
