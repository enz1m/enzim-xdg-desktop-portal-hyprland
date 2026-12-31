#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// A screen-sharing grant, redeemed with its token or by the program that holds it.
struct SScreencastGrant {
    enum eKind : uint8_t {
        KIND_OUTPUT,
        KIND_REGION,
        KIND_WINDOW,
    };

    // Names the grant in the store without revealing its token.
    std::string id;
    std::string token;
    std::string appID;
    eKind       kind = KIND_OUTPUT;
    std::string output;
    std::string outputIdentity;
    // Only session grants can match an output by its Wayland registry global.
    uint32_t    outputGlobal = 0;
    uint32_t    x = 0, y = 0, w = 0, h = 0;
    uint64_t    windowAddress = 0;
    std::string windowClass;
    bool        withCursor = false;
    uint32_t devices    = 0;
    bool     persistent = false;
    uint64_t issued     = 0;
    // A verified app ID or running program that needs no token for a session grant.
    std::string holder;
};

// Settings can revoke file-backed grants, and redemption rotates every grant token.
class CGrantStore {
  public:
    // An empty path keeps those grants in memory.
    explicit CGrantStore(std::string path, std::string sessionPath = "");

    static std::string defaultPath();

    // Named after the compositor instance, so signing out ends the grants in it.
    static std::string defaultSessionPath();

    // Only outputs and regions with a known monitor identity and app ID can persist.
    static bool persistable(const SScreencastGrant& grant);

    static bool sameMonitor(const SScreencastGrant& grant, const std::string* currentIdentity);

    // Replaces a grant for the same app and source; failures to persist fall back to a session grant.
    // The token is empty when nothing could be saved.
    SScreencastGrant issue(SScreencastGrant grant);

    // Consumes the token even if the app ID does not match. The grant itself stays when its
    // holder needs no token or, for a persistent grant, when keep is set.
    std::optional<SScreencastGrant> redeem(const std::string& token, const std::string& appID, bool keep = false);

    // Lists what a verified app or program may share without a token, latest choice first.
    // An empty appID leaves out persistent grants.
    std::vector<SScreencastGrant> remembered(const std::string& appID, const std::string& holder);

    // Drops session grants of programs that ended.
    void                            forgetEnded(const std::function<bool(const std::string&)>& runs);

    std::vector<SScreencastGrant>   persisted() const;

    static constexpr size_t         MAX_SESSION_GRANTS    = 32;
    static constexpr size_t         MAX_PERSISTENT_GRANTS = 64;

  private:
    bool                          editSession(const std::function<bool(std::vector<SScreencastGrant>&)>& edit);

    std::string                   m_path;
    std::string                   m_sessionPath;
    std::vector<SScreencastGrant> m_session;
};

std::string                   serializeGrants(const std::vector<SScreencastGrant>& grants);
std::vector<SScreencastGrant> parseGrants(const std::string& text);
