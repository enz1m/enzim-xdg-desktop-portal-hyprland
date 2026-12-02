#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// A screen-sharing grant redeemable only by the app that received its token.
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
    uint64_t    windowHandle = 0;
    std::string windowClass;
    bool        withCursor = false;
    uint32_t devices    = 0;
    bool     persistent = false;
    uint64_t issued     = 0;
};

// Settings can revoke file-backed grants, and redemption rotates every grant token.
class CGrantStore {
  public:
    // An empty path keeps every grant in memory.
    explicit CGrantStore(std::string path);

    static std::string defaultPath();

    // Only outputs and regions with a known monitor identity and app ID can persist.
    static bool persistable(const SScreencastGrant& grant);

    static bool sameMonitor(const SScreencastGrant& grant, const std::string* currentIdentity);

    // Replaces a grant for the same app and source; failures to persist fall back to a session grant.
    SScreencastGrant issue(SScreencastGrant grant);

    // Consumes the token even if the app ID does not match.
    std::optional<SScreencastGrant> redeem(const std::string& token, const std::string& appID);

    std::vector<SScreencastGrant>   persisted() const;

    static constexpr size_t         MAX_SESSION_GRANTS    = 32;
    static constexpr size_t         MAX_PERSISTENT_GRANTS = 64;

  private:
    std::string                   m_path;
    std::vector<SScreencastGrant> m_session;
};

std::string                   serializeGrants(const std::vector<SScreencastGrant>& grants);
std::vector<SScreencastGrant> parseGrants(const std::string& text);
