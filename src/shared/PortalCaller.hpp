#pragma once

#include <sdbus-c++/sdbus-c++.h>
#include <string>

// The program behind a portal session, as the kernel and its sandbox describe it.
struct SPortalCaller {
    std::string sandbox; // the Flatpak app ID, empty outside a sandbox
    std::string program; // the running process, never reused
    bool        opensWebLinks = false;
};

// Empty when the program is gone or cannot be identified. The app ID comes from the frontend
// and only helps to recognize an unsandboxed browser.
SPortalCaller identifyCaller(sdbus::IConnection& connection, const std::string& sessionHandle, const std::string& appID);

// Whether a program named by SPortalCaller::program still runs.
bool programRuns(const std::string& program);
