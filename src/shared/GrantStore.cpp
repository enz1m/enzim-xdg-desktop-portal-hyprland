#include "GrantStore.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <format>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

static constexpr const char* HEADER  = "enzim-screencast-grants 1";
static constexpr const char* FORMAT  = "enzim-screencast-grants ";
static constexpr const char* KINDS[] = {"output", "region", "window"};

static constexpr size_t      MAX_BYTES = 1 << 20;

static std::string           randomHex(size_t bytes) {
    std::string raw(bytes, '\0');
    size_t      filled = 0;
    while (filled < bytes) {
        const auto got = getrandom(raw.data() + filled, bytes - filled, 0);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            abort();
        }
        filled += got;
    }
    std::string hex;
    for (unsigned char c : raw)
        hex += std::format("{:02x}", c);
    return hex;
}

static std::string escape(const std::string& field) {
    std::string out;
    for (unsigned char c : field) {
        if (c == '%' || c == '\t' || c == '\n' || c == '\r' || c < 0x20)
            out += std::format("%{:02X}", c);
        else
            out += (char)c;
    }
    return out;
}

static std::optional<std::string> unescape(std::string_view field) {
    std::string out;
    for (size_t i = 0; i < field.size(); ++i) {
        if (field[i] != '%') {
            out += field[i];
            continue;
        }
        unsigned value = 0;
        if (i + 2 >= field.size())
            return std::nullopt;
        const auto res = std::from_chars(field.data() + i + 1, field.data() + i + 3, value, 16);
        if (res.ec != std::errc{} || res.ptr != field.data() + i + 3)
            return std::nullopt;
        out += (char)value;
        i += 2;
    }
    return out;
}

template <typename T>
static bool number(std::string_view text, T& out) {
    const auto res = std::from_chars(text.data(), text.data() + text.size(), out);
    return res.ec == std::errc{} && res.ptr == text.data() + text.size();
}

// Whether a later version wrote this, whose grants must survive a downgrade.
static bool newerFormat(std::string_view text) {
    if (!text.starts_with(FORMAT))
        return false;
    text.remove_prefix(std::string_view{FORMAT}.size());
    unsigned version = 0;
    return number(text.substr(0, text.find('\n')), version) && version > 1;
}

std::string serializeGrants(const std::vector<SScreencastGrant>& grants) {
    std::string text = std::string{HEADER} + "\n";
    for (const auto& g : grants) {
        text += std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}", g.persistent ? "grant" : "session", escape(g.id), escape(g.token), escape(g.appID),
                            KINDS[g.kind], escape(g.output), escape(g.outputIdentity), g.x, g.y, g.w, g.h, g.withCursor ? 1 : 0, g.devices, g.issued);
        if (!g.persistent)
            text += std::format("\t{}\t{}\t{}\t{}", escape(g.holder), g.outputGlobal, g.windowAddress, escape(g.windowClass));
        text += "\n";
    }
    return text;
}

std::vector<SScreencastGrant> parseGrants(const std::string& text) {
    std::vector<SScreencastGrant> grants;
    size_t                        start = 0;
    bool                          first = true;
    while (start < text.size()) {
        auto end = text.find('\n', start);
        if (end == std::string::npos)
            end = text.size();
        const std::string_view line{text.data() + start, end - start};
        start = end + 1;
        if (first) {
            first = false;
            if (line != HEADER)
                return {};
            continue;
        }
        std::vector<std::string_view> fields;
        size_t                        at = 0;
        while (true) {
            const auto tab = line.find('\t', at);
            fields.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
            if (tab == std::string_view::npos)
                break;
            at = tab + 1;
        }
        SScreencastGrant g;
        g.persistent = fields[0] == "grant";
        if (fields.size() != (g.persistent ? 14 : 18) || (!g.persistent && fields[0] != "session"))
            continue;
        auto id      = unescape(fields[1]);
        auto token   = unescape(fields[2]);
        auto app     = unescape(fields[3]);
        auto output  = unescape(fields[5]);
        auto ident   = unescape(fields[6]);
        if (!id || !token || !app || !output || !ident)
            continue;
        const auto kind = std::ranges::find(KINDS, fields[4]);
        if (kind == std::end(KINDS))
            continue;
        g.kind          = (SScreencastGrant::eKind)(kind - std::begin(KINDS));
        unsigned cursor = 0;
        if (!number(fields[7], g.x) || !number(fields[8], g.y) || !number(fields[9], g.w) || !number(fields[10], g.h) || !number(fields[11], cursor) ||
            !number(fields[12], g.devices) || !number(fields[13], g.issued))
            continue;
        g.id             = *id;
        g.token          = *token;
        g.appID          = *app;
        g.output         = *output;
        g.outputIdentity = *ident;
        g.withCursor     = cursor != 0;
        if (!g.persistent) {
            auto holder      = unescape(fields[14]);
            auto windowClass = unescape(fields[17]);
            if (!holder || !windowClass || !number(fields[15], g.outputGlobal) || !number(fields[16], g.windowAddress))
                continue;
            g.holder      = *holder;
            g.windowClass = *windowClass;
        }
        if (!g.persistent || CGrantStore::persistable(g))
            grants.push_back(std::move(g));
    }
    return grants;
}

namespace {
    // Serializes read-modify-write cycles with Settings and other backend instances.
    class CLockedFile {
      public:
        explicit CLockedFile(const std::string& path) : m_path(path) {
            if (path.empty() || !ensureParent())
                return;
            m_lock = open((path + ".lock").c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (m_lock >= 0 && flock(m_lock, LOCK_EX) != 0) {
                close(m_lock);
                m_lock = -1;
            }
        }
        ~CLockedFile() {
            if (m_lock >= 0)
                close(m_lock);
        }

        bool locked() const {
            return m_lock >= 0;
        }

        std::optional<std::vector<SScreencastGrant>> read() const {
            const int fd = open(m_path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0)
                return errno == ENOENT ? std::optional{std::vector<SScreencastGrant>{}} : std::nullopt;
            struct stat st{};
            std::string text;
            // Owner-only access prevents other users from planting grants.
            if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077) != 0) {
                close(fd);
                return std::nullopt;
            }
            char    buf[4096];
            ssize_t n;
            while ((n = ::read(fd, buf, sizeof(buf))) > 0 && text.size() < MAX_BYTES)
                text.append(buf, n);
            close(fd);
            if (n < 0)
                return std::nullopt;
            if (newerFormat(text))
                return std::nullopt;
            // A damaged file holds no grants and the next write replaces it.
            return text.size() < MAX_BYTES ? parseGrants(text) : std::vector<SScreencastGrant>{};
        }

        bool write(const std::vector<SScreencastGrant>& grants) const {
            std::string tmp = m_path + ".XXXXXX";
            const int   fd  = mkostemp(tmp.data(), O_CLOEXEC);
            if (fd < 0)
                return false;
            const auto text = serializeGrants(grants);
            bool       ok   = fchmod(fd, 0600) == 0;
            size_t     done = 0;
            while (ok && done < text.size()) {
                const auto n = ::write(fd, text.data() + done, text.size() - done);
                if (n < 0 && errno == EINTR)
                    continue;
                ok = n > 0;
                done += n > 0 ? n : 0;
            }
            ok = ok && fsync(fd) == 0;
            ok = close(fd) == 0 && ok;
            if (!ok || rename(tmp.c_str(), m_path.c_str()) != 0) {
                unlink(tmp.c_str());
                return false;
            }
            // The rename itself can still be lost to a power cut.
            const int dir = open(m_path.substr(0, m_path.rfind('/')).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (dir >= 0) {
                fsync(dir);
                close(dir);
            }
            return true;
        }

      private:
        bool ensureParent() const {
            const auto slash = m_path.rfind('/');
            if (slash == std::string::npos || slash == 0)
                return false;
            const auto dir = m_path.substr(0, slash);
            for (size_t at = 1; at <= dir.size(); ++at) {
                if (at != dir.size() && dir[at] != '/')
                    continue;
                if (mkdir(dir.substr(0, at).c_str(), 0700) != 0 && errno != EEXIST)
                    return false;
            }
            struct stat st{};
            return lstat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() && (st.st_mode & 022) == 0;
        }

        std::string m_path;
        int         m_lock = -1;
    };
}

static bool sameSource(const SScreencastGrant& a, const SScreencastGrant& b) {
    return a.kind == b.kind && a.output == b.output && a.outputIdentity == b.outputIdentity && a.windowAddress == b.windowAddress && a.x == b.x && a.y == b.y && a.w == b.w &&
        a.h == b.h;
}

CGrantStore::CGrantStore(std::string path, std::string sessionPath) : m_path(std::move(path)), m_sessionPath(std::move(sessionPath)) {}

std::string CGrantStore::defaultPath() {
    const char* state = getenv("XDG_STATE_HOME");
    const char* home  = getenv("HOME");
    std::string base;
    if (state && state[0] == '/')
        base = state;
    else if (home && home[0] == '/')
        base = std::string{home} + "/.local/state";
    else
        return "";
    return base + "/xdg-desktop-portal-hyprland/screencast-grants";
}

std::string CGrantStore::defaultSessionPath() {
    const char* runtime  = getenv("XDG_RUNTIME_DIR");
    const char* instance = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!runtime || runtime[0] != '/' || !instance || !*instance || std::string_view{instance}.contains('/'))
        return "";
    return std::format("{}/xdg-desktop-portal-hyprland/session-grants-{}", runtime, instance);
}

bool CGrantStore::persistable(const SScreencastGrant& grant) {
    if (grant.appID.empty() || grant.output.empty() || grant.outputIdentity.empty() || grant.outputIdentity == "unidentified output")
        return false;
    if (grant.kind == SScreencastGrant::KIND_REGION)
        return grant.w > 0 && grant.h > 0;
    return grant.kind == SScreencastGrant::KIND_OUTPUT;
}

bool CGrantStore::sameMonitor(const SScreencastGrant& grant, const std::string* currentIdentity) {
    return currentIdentity && !currentIdentity->empty() && *currentIdentity == grant.outputIdentity;
}

SScreencastGrant CGrantStore::issue(SScreencastGrant grant) {
    grant.token  = randomHex(32);
    grant.issued = grant.issued ? grant.issued : (uint64_t)time(nullptr);
    if (grant.id.empty())
        grant.id = randomHex(8);

    if (grant.persistent && persistable(grant)) {
        CLockedFile file{m_path};
        auto        grants = file.locked() ? file.read() : std::nullopt;
        if (grants) {
            // Persist at most one grant per app and source.
            std::erase_if(*grants, [&](const auto& g) { return g.id == grant.id || (g.appID == grant.appID && sameSource(g, grant)); });
            grants->push_back(grant);
            if (grants->size() > MAX_PERSISTENT_GRANTS)
                grants->erase(grants->begin(), grants->end() - MAX_PERSISTENT_GRANTS);
            if (file.write(*grants))
                return grant;
        }
    }

    grant.persistent = false;
    grant.devices    = 0;
    const bool saved = editSession([&](auto& grants) {
        std::erase_if(grants, [&](const auto& g) { return g.id == grant.id || (!grant.holder.empty() && g.holder == grant.holder && sameSource(g, grant)); });
        grants.push_back(grant);
        if (grants.size() > MAX_SESSION_GRANTS)
            grants.erase(grants.begin(), grants.end() - MAX_SESSION_GRANTS);
        return true;
    });
    if (!saved)
        grant.token.clear();
    return grant;
}

bool CGrantStore::editSession(const std::function<bool(std::vector<SScreencastGrant>&)>& edit) {
    if (m_sessionPath.empty())
        return edit(m_session);
    CLockedFile file{m_sessionPath};
    auto        grants = file.locked() ? file.read() : std::nullopt;
    return grants && edit(*grants) && file.write(*grants);
}

// Takes the token out of the list and returns its grant, which stays listed when keep says so.
static std::optional<SScreencastGrant> spend(std::vector<SScreencastGrant>& grants, const std::string& token, const std::string& appID,
                                             const std::function<bool(const SScreencastGrant&)>& keep) {
    const auto it = std::ranges::find_if(grants, [&](const auto& g) { return g.token == token; });
    if (it == grants.end())
        return std::nullopt;
    auto grant = *it;
    if (grant.appID == appID && keep(grant))
        it->token.clear();
    else
        grants.erase(it);
    return grant;
}

std::optional<SScreencastGrant> CGrantStore::redeem(const std::string& token, const std::string& appID, bool keep) {
    if (token.empty())
        return std::nullopt;

    // A token that reaches the wrong app is spent all the same.
    std::optional<SScreencastGrant> grant;
    const bool                      spent = editSession([&](auto& grants) {
        grant = spend(grants, token, appID, [](const auto& g) { return !g.holder.empty(); });
        return grant.has_value();
    });
    if (grant)
        return spent && grant->appID == appID ? grant : std::nullopt;

    CLockedFile file{m_path};
    auto        grants = file.locked() ? file.read() : std::nullopt;
    if (!grants)
        return std::nullopt;
    grant = spend(*grants, token, appID, [keep](const auto&) { return keep; });
    if (!grant || !file.write(*grants))
        return std::nullopt;
    return grant->appID == appID ? grant : std::nullopt;
}

std::vector<SScreencastGrant> CGrantStore::remembered(const std::string& appID, const std::string& holder) {
    std::vector<SScreencastGrant> found;
    if (!appID.empty())
        std::ranges::copy_if(persisted(), std::back_inserter(found), [&](const auto& g) { return g.appID == appID; });
    if (!holder.empty()) {
        editSession([&](auto& grants) {
            std::ranges::copy_if(grants, std::back_inserter(found), [&](const auto& g) { return g.holder == holder; });
            return false;
        });
    }
    std::ranges::stable_sort(found, std::ranges::greater{}, &SScreencastGrant::issued);
    return found;
}

void CGrantStore::forgetEnded(const std::function<bool(const std::string&)>& runs) {
    editSession([&](auto& grants) { return std::erase_if(grants, [&](const auto& g) { return g.holder.starts_with("program:") && !runs(g.holder); }) > 0; });
}

std::vector<SScreencastGrant> CGrantStore::persisted() const {
    CLockedFile file{m_path};
    auto        grants = file.locked() ? file.read() : std::nullopt;
    return grants.value_or(std::vector<SScreencastGrant>{});
}
