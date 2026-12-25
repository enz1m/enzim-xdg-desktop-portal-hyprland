#pragma once

#include <memory>
#include <sdbus-c++/sdbus-c++.h>
#include <hyprlang.hpp>

#include "wayland.hpp"
#include "../portals/Screencopy.hpp"
#include "../portals/Screenshot.hpp"
#include "../portals/GlobalShortcuts.hpp"
#include "../portals/InputCapture.hpp"
#include "../portals/RemoteDesktop.hpp"
#include "../helpers/Timer.hpp"
#include "../shared/ToplevelManager.hpp"
#include "../shared/ToplevelMappingManager.hpp"
#include <gbm.h>
#include <poll.h>
#include <xf86drm.h>

#include "hyprland-toplevel-export-v1.hpp"
#include "hyprland-global-shortcuts-v1.hpp"
#include "linux-dmabuf-v1.hpp"
#include "wlr-foreign-toplevel-management-unstable-v1.hpp"
#include "wlr-screencopy-unstable-v1.hpp"

#include "../includes.hpp"
#include "../dbusDefines.hpp"

#include <mutex>

struct pw_loop;
struct wl_seat;
struct zwlr_virtual_pointer_manager_v1;
struct zwp_virtual_keyboard_manager_v1;

class CCZxdgOutputManagerV1;
class CCZxdgOutputV1;
class CCHyprlandLockNotifierV1;
class CCExtImageCopyCaptureManagerV1;
class CCExtOutputImageCaptureSourceManagerV1;
class CCExtForeignToplevelImageCaptureSourceManagerV1;
class CCEnzuiRecorderConsentV1;
class CCHyprlandLockNotificationV1;

struct SOutput {
    SOutput(SP<CCWlOutput>);
    std::string         name;
    std::string         identity;
    std::string         description;
    SP<CCWlOutput>      output               = nullptr;
    SP<CCZxdgOutputV1>  xdgOutput            = nullptr;
    uint32_t            id                   = 0;
    float               refreshRate          = 60.0;
    wl_output_transform transform            = WL_OUTPUT_TRANSFORM_NORMAL;
    uint32_t            width                = 0;
    uint32_t            height               = 0;
    int32_t             x                    = 0;
    int32_t             y                    = 0;
    double              scale                = 1.0;
    int32_t             logicalX             = 0;
    int32_t             logicalY             = 0;
    int32_t             logicalWidth         = 0;
    int32_t             logicalHeight        = 0;
    bool                logicalPositionValid = false;
    bool                logicalSizeValid     = false;
};

struct SDMABUFModifier {
    uint32_t fourcc = 0;
    uint64_t mod    = 0;
};

class CPortalManager {
  public:
    CPortalManager();

    int                                          init();

    void                                         onGlobal(uint32_t name, const char* interface, uint32_t version);
    void                                         onGlobalRemoved(uint32_t name);

    sdbus::IConnection*                          getConnection();
    // The unique bus name of the peer whose method call is being handled.
    std::string caller();
    // Returns the caller's unique bus name or throws AccessDenied if it does not own the frontend name.
    std::string                                  requireFrontend();
    SOutput*                                     getOutputFromName(const std::string& name);
    std::vector<std::unique_ptr<SOutput>> const& getAllOutputs();

    struct {
        pw_loop* loop = nullptr;
    } m_sPipewire;

    struct {
        std::unique_ptr<CScreencopyPortal>      screencopy;
        std::unique_ptr<CScreenshotPortal>      screenshot;
        std::unique_ptr<CGlobalShortcutsPortal> globalShortcuts;
        std::unique_ptr<CInputCapturePortal>    inputCapture;
        std::unique_ptr<CRemoteDesktopPortal>   remoteDesktop;
    } m_sPortals;

    struct {
        std::unique_ptr<CToplevelManager>        toplevel;
        std::unique_ptr<CToplevelMappingManager> toplevelMapping;
    } m_sHelpers;

    struct {
        wl_display*                           display = nullptr;
        SP<CCWlRegistry>                      registry;
        SP<CCHyprlandToplevelExportManagerV1> hyprlandToplevelMgr;
        SP<CCZwpLinuxDmabufV1>                linuxDmabuf;
        SP<CCZwpLinuxDmabufFeedbackV1>        linuxDmabufFeedback;
        SP<CCZxdgOutputManagerV1>             xdgOutputManager;
        SP<CCWlShm>                           shm;
        SP<CCHyprlandLockNotifierV1>          lockNotifier;
        SP<CCHyprlandLockNotificationV1>      lockNotification;
        bool                                  locked = false;
        SP<CCExtImageCopyCaptureManagerV1>                  imageCopy;
        SP<CCExtOutputImageCaptureSourceManagerV1>          outputSource;
        SP<CCExtForeignToplevelImageCaptureSourceManagerV1> toplevelSource;
        SP<CCEnzuiRecorderConsentV1>                        recorderConsent;
        uint32_t                                            toplevelListGlobal         = 0;
        zwlr_virtual_pointer_manager_v1*      enzuiVirtualPointer        = nullptr;
        uint32_t                              enzuiVirtualPointerVersion = 0;
        uint32_t                              assistantInputGlobal       = 0;
        uint32_t                              assistantInputVersion      = 0;
        zwp_virtual_keyboard_manager_v1*      enzuiVirtualKeyboard       = nullptr;
        wl_seat*                              enzuiSeat                  = nullptr;
        gbm_bo*                               gbm       = nullptr;
        gbm_device*                           gbmDevice = nullptr;
        struct {
            void*  formatTable     = nullptr;
            size_t formatTableSize = 0;
            bool   deviceUsed      = false;
            bool   done            = false;
        } dma;
    } m_sWaylandConnection;

    struct {
        std::unique_ptr<Hyprlang::CConfig> config;
    } m_sConfig;

    std::vector<SDMABUFModifier> m_vDMABUFMods;

    void                         addTimer(const CTimer& timer);

    gbm_device*                  createGBMDevice(drmDevice* dev);

    void                         addFdToEventLoop(int fd, short events, std::function<void()> callback);
    void                         removeFdFromEventLoop(int fd);

    // terminate after the event loop has been created. Before we can exit()
    void terminate();

  private:
    enum class eLoopEnd {
        TERMINATED,
        RECONNECT,
    };

    enum class eConnect {
        CONNECTED,
        NO_COMPOSITOR,
        NOT_ADMITTED,
    };

    eConnect connectWayland();
    void     disconnectWayland();
    eLoopEnd runEventLoop();
    // Drops the Wayland side and connects again, keeping the D-Bus name.
    void     requestReconnect();
    bool     stopping() const;
    void     wakePollThread();
    void  setupXDGOutput(SOutput* output);

    std::atomic<bool> m_bTerminate = false;
    std::atomic<bool> m_bReconnect = false;
    bool              m_bCaptureRetried = false;
    int               m_iWakeFd    = -1;
    pid_t m_iPID       = 0;

    struct {
        std::condition_variable              loopSignal;
        std::mutex                           loopMutex;
        std::atomic<bool>                    shouldProcess = false;
        std::mutex                           loopRequestMutex;
        std::vector<pollfd>                  pollFds;
        std::map<int, std::function<void()>> pollCallbacks;
    } m_sEventLoopInternals;

    struct {
        std::condition_variable              loopSignal;
        std::mutex                           loopMutex;
        std::atomic<bool>                     shouldProcess = false;
        std::vector<std::unique_ptr<CTimer>> timers;
        std::unique_ptr<std::thread>         thread;
    } m_sTimersThread;

    std::unique_ptr<sdbus::IConnection>   m_pConnection;
    std::vector<std::unique_ptr<SOutput>> m_vOutputs;

    std::mutex                            m_mEventLock;
};

inline std::unique_ptr<CPortalManager> g_pPortalManager;
