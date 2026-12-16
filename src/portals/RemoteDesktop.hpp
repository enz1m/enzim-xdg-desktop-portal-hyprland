#pragma once

#include <sdbus-c++/sdbus-c++.h>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include "../dbusDefines.hpp"

struct enzui_assistant_input_v1;
struct zwlr_virtual_pointer_v1;
struct zwp_virtual_keyboard_v1;
struct xkb_context;
struct xkb_keymap;
struct xkb_state;
struct eis;
struct eis_client;
struct eis_seat;
struct eis_device;
struct eis_event;

// RemoteDesktop v2 shares ScreenCast sessions and accepts input after consent.
class CRemoteDesktopPortal {
  public:
    CRemoteDesktopPortal();
    ~CRemoteDesktopPortal();

    // Called once, after the core's own fds are in the event loop.
    void attachEventLoop();
    void suspendInput();

    enum eDevices : uint32_t {
        DEVICE_KEYBOARD = 1,
        DEVICE_POINTER  = 2,
    };

  private:
    struct SSession {
        uint64_t                 id = 0;
        std::string              appID;
        std::string              assistantHandle;
        enzui_assistant_input_v1* assistantScope = nullptr;
        bool                     assistantAttached = false;
        bool                     assistantRevoked = false;
        uint32_t                 requested = 0;
        uint32_t                 granted   = 0;
        bool                     started   = false;
        zwlr_virtual_pointer_v1* pointer   = nullptr;
        zwp_virtual_keyboard_v1* keyboard  = nullptr;
        xkb_state*               state     = nullptr;
        uint32_t                 modifiers[4] = {0, 0, 0, 0};
        // Absolute pointer extent in output coordinates, or zero without a shared output.
        uint32_t                 width = 0, height = 0;
        // The session's EIS server; once connected, the Notify methods refuse.
        eis*                     eisContext  = nullptr;
        eis_client*              eisClient   = nullptr;
        eis_seat*                eisSeat     = nullptr;
        eis_device*              eisPointer  = nullptr;
        eis_device*              eisAbsolute = nullptr;
        eis_device*              eisKeyboard = nullptr;
    };

    dbUasv    onCreateSession(sdbus::ObjectPath requestHandle, sdbus::ObjectPath sessionHandle, std::string appID, std::unordered_map<std::string, sdbus::Variant> opts);
    dbUasv    onSelectDevices(sdbus::ObjectPath requestHandle, sdbus::ObjectPath sessionHandle, std::string appID, std::unordered_map<std::string, sdbus::Variant> opts);
    using StartResult = sdbus::Result<uint32_t, std::unordered_map<std::string, sdbus::Variant>>;
    void      onStart(StartResult&& result, sdbus::ObjectPath requestHandle, sdbus::ObjectPath sessionHandle, std::string appID, std::string parentWindow,
                      std::unordered_map<std::string, sdbus::Variant> opts);
    void      finishStart(const std::string& sessionHandle, bool sharing, std::unordered_map<std::string, sdbus::Variant> results,
                          std::shared_ptr<StartResult> reply);
    sdbus::UnixFd onConnectToEIS(sdbus::ObjectPath sessionHandle, std::string appID, std::unordered_map<std::string, sdbus::Variant> opts);

    // The session, when the method call being handled comes from its creator.
    std::unordered_map<std::string, SSession>::iterator callerSession(sdbus::ObjectPath sessionHandle);
    SSession* active(const std::string& sessionHandle, uint32_t device);
    SSession* notifiable(const std::string& sessionHandle, uint32_t device);
    bool                                                verifyAssistantSession(const std::string& handle);
    // Asks the user without blocking the bus; `done` gets (granted, persist).
    void askControl(const std::string& sessionHandle, const SSession& session, bool sharing, bool offerPersist,
                    std::function<void(bool, bool)> done);
    void closeConsent(const std::string& sessionHandle);
    void      ensureDevices(const std::string& sessionHandle, SSession& session);
    void                                                releaseDevices(SSession& session);
    void      forget(const std::string& sessionHandle);
    bool      scopeAssistant(SSession& session);
    void      revokeAssistant(SSession& session);
    void      keyboardKey(SSession& session, uint32_t keycode, uint32_t state);
    void      pointerAbsolute(SSession& session, double x, double y);
    void      axis(SSession& session, double dx, double dy, bool finish);
    void      axisDiscrete(SSession& session, uint32_t axis, int32_t steps);
    void      frame(SSession& session);
    void      eisReady();
    void      eisDispatch(const std::string& sessionHandle);
    void      eisEvent(const std::string& sessionHandle, SSession& session, eis_event* event);
    void      eisBind(SSession& session, eis_event* event);
    void      eisClose(SSession& session);
    void      flush();
    uint32_t  now();
    uint32_t  available();

    std::unique_ptr<sdbus::IObject>           m_object;
    std::unordered_map<std::string, SSession> m_sessions;
    uint64_t                                  m_nextID = 1;
    int                                       m_epoll  = -1;
    xkb_context*                              m_xkb    = nullptr;
    xkb_keymap*                               m_keymap = nullptr;
    int                                       m_keymapFd   = -1;
    uint32_t                                  m_keymapSize = 0;
    uint32_t                                  m_consentSerial = 0;
    struct SConsent {
        sdbus::ObjectPath             handle;
        std::shared_ptr<sdbus::IProxy> proxy;
    };
    // Open consent prompts by session; a closed session closes its prompt.
    std::unordered_map<std::string, SConsent> m_consents;

    const sdbus::InterfaceName INTERFACE_NAME = sdbus::InterfaceName{"org.freedesktop.impl.portal.RemoteDesktop"};
    const sdbus::ObjectPath    OBJECT_PATH    = sdbus::ObjectPath{"/org/freedesktop/portal/desktop"};
};
