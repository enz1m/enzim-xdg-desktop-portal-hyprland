#include "Screencopy.hpp"
#include "../core/PortalManager.hpp"
#include "../helpers/Log.hpp"
#include "../helpers/MiscFunctions.hpp"
#include "../shared/SharingSite.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <memory>
#include <poll.h>
#include <libdrm/drm_fourcc.h>
#include <pipewire/pipewire.h>
#include "linux-dmabuf-v1.hpp"
#include <unistd.h>
#include <hyprutils/math/Vector2D.hpp>

using namespace Hyprutils::Math;

constexpr static int MAX_RETRIES        = 10;
constexpr static int MAX_DMABUF_RETRIES = 2;

void                 CScreencopyPortal::addRestoreData(SSession& session, std::unordered_map<std::string, sdbus::Variant>& results) {
    // An app that never asks to be remembered cannot use a new token for the grant it holds.
    if (!session.selection.allowToken || (session.persistMode == 0 && session.restoredGrant))
        return;

    const auto&      data = session.selection;
    SScreencastGrant grant{.appID = session.appid, .withCursor = session.cursorMode == EMBEDDED};
    grant.holder = session.holder;
    if (session.restoredGrant) {
        grant.id     = session.restoredGrant->id;
        grant.holder = session.restoredGrant->holder;
    }

    switch (data.type) {
        case TYPE_GEOMETRY:
            grant.kind = SScreencastGrant::KIND_REGION;
            grant.x    = data.x;
            grant.y    = data.y;
            grant.w    = data.w;
            grant.h    = data.h;
            [[fallthrough]];
        case TYPE_OUTPUT:
            grant.output = data.output;
            if (const auto* output = g_pPortalManager->getOutputFromName(data.output)) {
                grant.outputIdentity = output->identity;
                grant.outputGlobal   = output->id;
            }
            break;
        case TYPE_WINDOW:
            grant.kind        = SScreencastGrant::KIND_WINDOW;
            grant.windowClass = data.windowClass;
            if (g_pPortalManager->m_sHelpers.toplevelMapping && data.windowHandle)
                grant.windowAddress = g_pPortalManager->m_sHelpers.toplevelMapping->getWindowForToplevel(data.windowHandle);
            break;
        default: Debug::log(ERR, "[screencopy] wonk selection in token saving"); break;
    }
    grant.persistent = data.persist;
    grant.devices    = session.grantDevices;

    m_grants.forgetEnded(programRuns);
    const auto issued = m_grants.issue(std::move(grant));
    if (issued.token.empty()) {
        Debug::log(ERR, "[screencopy] The choice could not be saved");
        return;
    }
    Debug::log(LOG, "[screencopy] Issued a {} grant", issued.persistent ? "persistent" : "session");

    if (session.persistMode == 0)
        return;
    std::unordered_map<std::string, sdbus::Variant> mapData;
    mapData["token"] = sdbus::Variant{issued.token};
    results["restore_data"] = sdbus::Variant{sdbus::Struct<std::string, uint32_t, sdbus::Variant>{"hyprland", 3, sdbus::Variant{mapData}}};
    results["persist_mode"] = sdbus::Variant{std::min(session.persistMode, issued.persistent ? 2u : 1u)};
}

std::optional<SScreencastGrant> CScreencopyPortal::redeemRestoreData(const sdbus::Variant& restoreData, const SSession& session) {
    // Restore data reaches this backend through the frontend's permission store, which other local
    // processes can write: only a token this backend issued to the same app skips the picker.
    if (session.caller.opensWebLinks)
        return std::nullopt;
    try {
        auto suv = restoreData.get<sdbus::Struct<std::string, uint32_t, sdbus::Variant>>();
        if (suv.get<0>() != "hyprland" || suv.get<1>() != 3) {
            Debug::log(LOG, "[screencopy] Restore token from {} ver {}, ignoring", suv.get<0>(), suv.get<1>());
            return std::nullopt;
        }
        const auto sv    = suv.get<2>().get<std::unordered_map<std::string, sdbus::Variant>>();
        const auto TOKEN = sv.find("token");
        if (TOKEN == sv.end() || !TOKEN->second.containsValueOfType<std::string>())
            return std::nullopt;
        auto grant = m_grants.redeem(TOKEN->second.get<std::string>(), session.appid, mayAlwaysShare(session));
        Debug::log(LOG, "[screencopy] Restore token {}", grant ? (grant->persistent ? "persistent" : "for this session") : "unknown, ignoring");
        return grant;
    } catch (std::exception& e) {
        Debug::log(LOG, "[screencopy] Malformed restore data: {}", e.what());
        return std::nullopt;
    }
}

bool CScreencopyPortal::grantStillMatches(const SScreencastGrant& grant) {
    if (grant.kind == SScreencastGrant::KIND_WINDOW)
        return !grant.windowClass.empty() && g_pPortalManager->m_sHelpers.toplevel->handleFromClass(grant.windowClass);
    const auto* output = g_pPortalManager->getOutputFromName(grant.output);
    if (!output)
        return false;
    if (grant.kind == SScreencastGrant::KIND_REGION && output->logicalSizeValid &&
        ((uint64_t)grant.x + grant.w > (uint64_t)output->logicalWidth || (uint64_t)grant.y + grant.h > (uint64_t)output->logicalHeight))
        return false;
    if (grant.outputIdentity.empty() || grant.outputIdentity == "unidentified output")
        return !grant.persistent && grant.outputGlobal == output->id;
    return CGrantStore::sameMonitor(grant, &output->identity);
}

bool CScreencopyPortal::mayAlwaysShare(const SSession& session) {
    // A browser passes its permission on to websites, and the frontend also names unsandboxed apps.
    return !session.remote && !session.caller.sandbox.empty() && session.caller.sandbox == session.appid && !session.caller.opensWebLinks;
}

std::optional<SScreencastGrant> CScreencopyPortal::rememberedChoice(const SSession& session) {
    if (g_pPortalManager->m_sWaylandConnection.locked)
        return std::nullopt;
    for (const auto& grant : m_grants.remembered(mayAlwaysShare(session) ? session.appid : "", session.holder)) {
        const bool     ISWINDOW = grant.kind == SScreencastGrant::KIND_WINDOW;
        const uint32_t COVERS   = ISWINDOW ? WINDOW : grant.kind == SScreencastGrant::KIND_REGION ? MONITOR | VIRTUAL : MONITOR;
        if (!(session.types & COVERS))
            continue;
        if (ISWINDOW) {
            // Window addresses follow the list of windows.
            wl_display_roundtrip(g_pPortalManager->m_sWaylandConnection.display);
            const auto TOPLEVEL = g_pPortalManager->m_sHelpers.toplevel->handleFromAddress(grant.windowAddress);
            if (!TOPLEVEL || TOPLEVEL->windowClass != grant.windowClass)
                continue;
        }
        if (grantStillMatches(grant))
            return grant;
    }
    return std::nullopt;
}

CScreencopyPortal::SSession* CScreencopyPortal::callerSession(sdbus::ObjectPath& sessionHandle) {
    const auto PSESSION = getSession(sessionHandle);
    if (!PSESSION || !PSESSION->session || PSESSION->session->owner != g_pPortalManager->caller())
        return nullptr;
    return PSESSION;
}

dbUasv CScreencopyPortal::onCreateSession(sdbus::ObjectPath requestHandle, sdbus::ObjectPath sessionHandle, std::string appID,
                                          std::unordered_map<std::string, sdbus::Variant> opts) {
    g_pPortalManager->requireFrontend();
    g_pPortalManager->m_sHelpers.toplevel->activate();

    Debug::log(LOG, "[screencopy] New session:");
    Debug::log(LOG, "[screencopy]  | {}", requestHandle.c_str());
    Debug::log(LOG, "[screencopy]  | {}", sessionHandle.c_str());
    Debug::log(LOG, "[screencopy]  | appid: {}", appID);

    const Hyprutils::Memory::CWeakPointer<SSession> PSESSION = m_vSessions.emplace_back(Hyprutils::Memory::makeUnique<SSession>(appID, requestHandle, sessionHandle));
    PSESSION->self                                           = PSESSION;
    PSESSION->caller                                         = identifyCaller(*g_pPortalManager->getConnection(), sessionHandle, appID);

    // create objects
    PSESSION->session            = createDBusSession(sessionHandle);
    PSESSION->session->onDestroy = [PSESSION, this]() {
        if (PSESSION->sharingData.active) {
            m_pPipewire->destroyStream(PSESSION.get());
            Debug::log(LOG, "[screencopy] Stream destroyed");
        }
        PSESSION->recorder.reset();
        PSESSION->session.reset();
        Debug::log(LOG, "[screencopy] Session destroyed");

        // deactivate toplevel so it doesn't listen and waste battery
        g_pPortalManager->m_sHelpers.toplevel->deactivate();
    };
    PSESSION->request            = createDBusRequest(requestHandle);
    PSESSION->request->onDestroy = [PSESSION]() { PSESSION->request.release(); };

    return {0, {}};
}

dbUasv CScreencopyPortal::onSelectSources(sdbus::ObjectPath requestHandle, sdbus::ObjectPath sessionHandle, std::string appID,
                                          std::unordered_map<std::string, sdbus::Variant> options) {
    Debug::log(LOG, "[screencopy] SelectSources:");
    // The handle can name a website, which is not for the log.
    Debug::log(LOG, "[screencopy]  | {}", sessionHandle.c_str());
    Debug::log(LOG, "[screencopy]  | appid: {}", appID);

    const auto PSESSION = callerSession(sessionHandle);

    if (!PSESSION) {
        Debug::log(ERR, "[screencopy] SelectSources: no session found??");
        throw sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.NotFound"}, "No session found"};
    }

    std::optional<SScreencastGrant> restoreData = std::exchange(PSESSION->pendingRestore, std::nullopt);

    for (auto& [key, val] : options) {

        if (key == "cursor_mode") {
            PSESSION->cursorMode = val.get<uint32_t>();
            Debug::log(LOG, "[screencopy] option cursor_mode to {}", PSESSION->cursorMode);
        } else if (key == "restore_data") {
            if (!restoreData)
                restoreData = redeemRestoreData(val, *PSESSION);
        } else if (key == "types") {
            PSESSION->types = val.get<uint32_t>();
        } else if (key == "persist_mode") {
            PSESSION->persistMode = val.get<uint32_t>();
            Debug::log(LOG, "[screencopy] option persist_mode to {}", PSESSION->persistMode);
        } else {
            Debug::log(LOG, "[screencopy] unused option {}", key);
        }
    }

    PSESSION->focusUntil = {};
    PSESSION->restoredGrant.reset();
    PSESSION->recorder.reset();
    PSESSION->holder.clear();
    if (restoreData && !grantStillMatches(*restoreData))
        restoreData.reset();
    if (!restoreData) {
        PSESSION->recorder = PSESSION->cursorMode == METADATA ? CPointerCapture::recorderSession(sessionHandle) : nullptr;
        // Remote control, websites and the recorder's clicks are asked about every time.
        if (!PSESSION->recorder && !PSESSION->remote && !PSESSION->caller.opensWebLinks)
            PSESSION->holder = PSESSION->caller.sandbox.empty() ? PSESSION->caller.program : PSESSION->caller.sandbox;
        if (!PSESSION->holder.empty())
            restoreData = rememberedChoice(*PSESSION);
    }
    SSelectionData SHAREDATA;
    if (restoreData) {
        Debug::log(LOG, "[screencopy] restore data valid, not prompting");

        const bool WINDOW      = restoreData->kind == SScreencastGrant::KIND_WINDOW;
        const auto HANDLEMATCH = WINDOW ? g_pPortalManager->m_sHelpers.toplevel->handleFromAddress(restoreData->windowAddress) : nullptr;

        SHAREDATA.output       = restoreData->output;
        SHAREDATA.type         = WINDOW ? TYPE_WINDOW : (restoreData->kind == SScreencastGrant::KIND_REGION ? TYPE_GEOMETRY : TYPE_OUTPUT);
        SHAREDATA.windowHandle = WINDOW ? (HANDLEMATCH ? HANDLEMATCH->handle : g_pPortalManager->m_sHelpers.toplevel->handleFromClass(restoreData->windowClass)->handle) : nullptr;
        SHAREDATA.windowClass  = restoreData->windowClass;
        SHAREDATA.allowToken   = true;
        SHAREDATA.persist      = restoreData->persistent && PSESSION->persistMode == 2;

        if (restoreData->kind == SScreencastGrant::KIND_REGION) {
            SHAREDATA.x = restoreData->x;
            SHAREDATA.y = restoreData->y;
            SHAREDATA.w = restoreData->w;
            SHAREDATA.h = restoreData->h;
        }
        PSESSION->restoredGrant = std::move(restoreData);
    } else {
        Debug::log(LOG, "[screencopy] restore data invalid / missing, prompting");

        SPickerOffer offer{.input = !!PSESSION->recorder};
        if (!PSESSION->caller.opensWebLinks && (!PSESSION->holder.empty() || PSESSION->persistMode != 0))
            offer.remember = !PSESSION->holder.empty() && PSESSION->holder == PSESSION->caller.sandbox ? "signout" : "close";
        offer.always = !PSESSION->holder.empty() && mayAlwaysShare(*PSESSION);
        // Persisting needs an app id to tie the grant to and a frontend that keeps the token.
        offer.afterRestart = !offer.always && PSESSION->persistMode == 2 && !PSESSION->appid.empty() && !PSESSION->caller.opensWebLinks;
        // The sandbox vouches for the browser, whose engine names the site.
        if (PSESSION->caller.sandbox == "dev.enzim.Browser" && !PSESSION->remote)
            offer.site = sharingSite(requestHandle);
        SHAREDATA          = promptForScreencopySelection(offer, PSESSION->appid);

        if (SHAREDATA.type == TYPE_WINDOW)
            PSESSION->focusUntil = std::chrono::steady_clock::now() + std::chrono::seconds(5);

        // Declined: the pointer is drawn into the picture, as in any other recording.
        if (PSESSION->recorder && !SHAREDATA.input) {
            PSESSION->recorder.reset();
            PSESSION->cursorMode = EMBEDDED;
        }
    }

    Debug::log(LOG, "[screencopy] SHAREDATA returned selection {}", (int)SHAREDATA.type);

    if (SHAREDATA.type == TYPE_WINDOW && !m_sState.toplevel) {
        Debug::log(ERR, "[screencopy] Requested type window for no toplevel export protocol!");
        SHAREDATA.type = TYPE_INVALID;
    } else if (SHAREDATA.type == TYPE_OUTPUT || SHAREDATA.type == TYPE_GEOMETRY) {
        const auto POUTPUT = g_pPortalManager->getOutputFromName(SHAREDATA.output);

        if (POUTPUT) {
            static auto* const* PFPS = (Hyprlang::INT* const*)g_pPortalManager->m_sConfig.config->getConfigValuePtr("screencopy:max_fps")->getDataStaticPtr();

            if (**PFPS <= 0)
                PSESSION->sharingData.framerate = POUTPUT->refreshRate;
            else
                PSESSION->sharingData.framerate = std::clamp(POUTPUT->refreshRate, 1.F, (float)**PFPS);
        }
    }

    PSESSION->selection = SHAREDATA;

    return {SHAREDATA.type == TYPE_INVALID ? 1 : 0, {}};
}

// Keep dispatching the default queue so format or activation events precede
// the sync reply. Neither a full socket nor unrelated events extend the wait.
static bool waitForSync(wl_display* display, std::chrono::seconds timeout) {
    using namespace std::chrono;
    const auto DEADLINE = steady_clock::now() + timeout;
    bool done = false;
    static constexpr wl_callback_listener LISTENER = {
        .done = [](void* data, wl_callback*, uint32_t) { *static_cast<bool*>(data) = true; },
    };
    const std::unique_ptr<wl_callback, decltype(&wl_callback_destroy)> SYNC(wl_display_sync(display), wl_callback_destroy);
    if (!SYNC || wl_callback_add_listener(SYNC.get(), &LISTENER, &done) < 0)
        return false;

    while (steady_clock::now() < DEADLINE) {
        if (wl_display_dispatch_pending(display) < 0)
            return false;
        if (done)
            return steady_clock::now() < DEADLINE && !wl_display_get_error(display);

        pollfd fd{wl_display_get_fd(display), POLLIN, 0};
        if (wl_display_flush(display) < 0) {
            if (errno != EAGAIN)
                return false;
            fd.events |= POLLOUT;
        }
        if (wl_display_prepare_read(display) != 0)
            continue;
        const auto LEFT = ceil<milliseconds>(DEADLINE - steady_clock::now()).count();
        const int RET = LEFT > 0 ? poll(&fd, 1, static_cast<int>(LEFT)) : 0;
        if (RET > 0 && (fd.revents & POLLIN) && !(fd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            if (wl_display_read_events(display) < 0)
                return false;
        } else {
            const bool RETRY = RET < 0 && errno == EINTR;
            wl_display_cancel_read(display);
            if (!RETRY && (RET <= 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL))))
                return false;
        }
    }
    return false;
}

// The public ScreenCast frontend filters unknown Start options, but preserves
// the request token. The opt-in never identifies a target or outlives Start.
static bool activatePickedWindow(const SP<CCZwlrForeignToplevelHandleV1>& handle) {
    const auto& WL = g_pPortalManager->m_sWaylandConnection;
    if (!WL.enzuiSeat || !handle)
        return false;

    const auto& WINDOWS = g_pPortalManager->m_sHelpers.toplevel->m_vToplevels;
    const auto  MATCH   = [&handle](const auto& window) { return window->handle == handle; };
    if (!std::ranges::any_of(WINDOWS, MATCH))
        return false;

    handle->sendActivate(reinterpret_cast<wl_proxy*>(WL.enzuiSeat));
    if (!waitForSync(WL.display, std::chrono::seconds(1)))
        return false;

    // Closed windows leave the list during dispatch. Never match by app id.
    const auto IT = std::ranges::find_if(WINDOWS, MATCH);
    return IT != WINDOWS.end() && (*IT)->activated;
}

dbUasv CScreencopyPortal::onStart(sdbus::ObjectPath requestHandle, sdbus::ObjectPath sessionHandle, std::string appID, std::string parentWindow,
                                  std::unordered_map<std::string, sdbus::Variant> opts) {
    Debug::log(LOG, "[screencopy] Start:");
    Debug::log(LOG, "[screencopy]  | {}", requestHandle.c_str());
    Debug::log(LOG, "[screencopy]  | {}", sessionHandle.c_str());
    Debug::log(LOG, "[screencopy]  | appid: {}", appID);
    Debug::log(LOG, "[screencopy]  | parent_window: {}", parentWindow);

    const auto PSESSION = callerSession(sessionHandle);

    if (!PSESSION) {
        Debug::log(ERR, "[screencopy] Start: no session found??");
        throw sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.NotFound"}, "No session found"};
    }

    const auto DEADLINE = std::exchange(PSESSION->focusUntil, {});
    const auto TOKEN    = std::string_view(requestHandle.c_str());
    const bool FOCUS    = TOKEN.substr(TOKEN.rfind('/') + 1).starts_with("enzim_focus_once_") && PSESSION->selection.type == TYPE_WINDOW;

    // PipeWire can start after the portal.
    if (!m_pPipewire->good())
        m_pPipewire = std::make_unique<CPipewireConnection>();

    if (!m_pPipewire->good())
        return {2, {}};

    if (!startSharing(PSESSION)) {
        m_pPipewire->destroyStream(PSESSION);
        return {2, {}};
    }

    std::unordered_map<std::string, sdbus::Variant> options;
    if (FOCUS)
        options["enzim_focused"] = sdbus::Variant{std::chrono::steady_clock::now() < DEADLINE && activatePickedWindow(PSESSION->selection.windowHandle)};
    if (PSESSION->selection.type == TYPE_WINDOW && !PSESSION->selection.windowHandle)
        return {2, {}};

    addRestoreData(*PSESSION, options);

    uint32_t type = 0;
    switch (PSESSION->selection.type) {
        case TYPE_OUTPUT: type = MONITOR; break;
        case TYPE_WINDOW: type = WINDOW; break;
        case TYPE_GEOMETRY:
        case TYPE_WORKSPACE: type = VIRTUAL; break;
        default: type = 0; break;
    }
    options["source_type"] = sdbus::Variant{type};

    std::vector<sdbus::Struct<uint32_t, std::unordered_map<std::string, sdbus::Variant>>> streams;

    std::unordered_map<std::string, sdbus::Variant>                                       streamData;
    streamData["size"]        = sdbus::Variant{sdbus::Struct<int32_t, int32_t>{PSESSION->sharingData.frameInfoSHM.w, PSESSION->sharingData.frameInfoSHM.h}};
    streamData["source_type"] = sdbus::Variant{uint32_t{type}};

    if (PSESSION->selection.type == TYPE_OUTPUT) {
        if (const auto* output = g_pPortalManager->getOutputFromName(PSESSION->selection.output)) {
            streamData["mapping_id"] = sdbus::Variant{output->name};
            if (output->logicalPositionValid)
                streamData["position"] = sdbus::Variant{sdbus::Struct<int32_t, int32_t>{output->logicalX, output->logicalY}};
            if (output->logicalSizeValid)
                streamData["size"] = sdbus::Variant{sdbus::Struct<int32_t, int32_t>{output->logicalWidth, output->logicalHeight}};
        }
    }

    if (PSESSION->sharingData.pipewireSerial != 0)
        streamData["pipewire-serial"] = sdbus::Variant{PSESSION->sharingData.pipewireSerial};

    streams.emplace_back(sdbus::Struct<uint32_t, std::unordered_map<std::string, sdbus::Variant>>{PSESSION->sharingData.nodeID, streamData});

    options["streams"] = sdbus::Variant{streams};

    return {0, options};
}

bool CScreencopyPortal::startSharing(CScreencopyPortal::SSession* pSession) {
    pSession->sharingData.active = true;

    startFrameCopy(pSession);

    if (!pSession->sharingData.frameCallback && !pSession->sharingData.windowFrameCallback)
        return false;

    if (!waitForSync(g_pPortalManager->m_sWaylandConnection.display, std::chrono::seconds(5)))
        return false;

    if (pSession->selection.type == TYPE_WINDOW && !pSession->selection.windowHandle)
        return false;

    if (pSession->sharingData.frameInfoDMA.fmt == DRM_FORMAT_INVALID) {
        Debug::log(ERR, "[screencopy] Couldn't obtain a format from dma");
        return false;
    }

    m_pPipewire->createStream(pSession);
    followPointer(pSession);

    while (pSession->sharingData.nodeID == SPA_ID_INVALID) {
        int ret = pw_loop_iterate(g_pPortalManager->m_sPipewire.loop, 0);
        if (ret < 0) {
            Debug::log(ERR, "[pipewire] pw_loop_iterate failed with {}", spa_strerror(ret));
            return false;
        }
    }

    Debug::log(LOG, "[screencopy] Sharing initialized");

    g_pPortalManager->m_sPortals.screencopy->queueNextShareFrame(pSession);

    Debug::log(TRACE, "[sc] queued frame in {}ms", 1000.0 / pSession->sharingData.framerate);
    return true;
}

void CScreencopyPortal::followPointer(CScreencopyPortal::SSession* pSession) {
    if (pSession->cursorMode != METADATA || !CPointerCapture::supported())
        return;

    const auto ONCHANGE = [this, pSession] { m_pPipewire->enqueuePointer(pSession); };
    if (pSession->selection.type == TYPE_WINDOW)
        pSession->pointer = std::make_unique<CPointerCapture>(
            g_pPortalManager->m_sHelpers.toplevelMapping ? g_pPortalManager->m_sHelpers.toplevelMapping->getWindowForToplevel(pSession->selection.windowHandle) : 0, ONCHANGE);
    else if (const auto* output = g_pPortalManager->getOutputFromName(pSession->selection.output))
        pSession->pointer = std::make_unique<CPointerCapture>(output->output, ONCHANGE);

    const auto& SELECTION = pSession->selection;
    const bool  PART      = SELECTION.type == TYPE_GEOMETRY;
    if (pSession->pointer && pSession->recorder)
        pSession->pointer->shareInput(pSession->recorder, PART ? SELECTION.x : 0, PART ? SELECTION.y : 0, PART ? SELECTION.w : 0, PART ? SELECTION.h : 0);
}

void CScreencopyPortal::startFrameCopy(CScreencopyPortal::SSession* pSession) {
    pSession->startCopy();

    Debug::log(TRACE, "[screencopy] frame callbacks initialized");
}

void CScreencopyPortal::SSession::startCopy() {
    const auto     POUTPUT       = g_pPortalManager->getOutputFromName(selection.output);
    const uint32_t OVERLAYCURSOR = cursorMode == EMBEDDED ? 1 : 0;

    if (!sharingData.active) {
        Debug::log(TRACE, "[sc] startFrameCopy: not copying, inactive session");
        return;
    }

    if (!POUTPUT && (selection.type == TYPE_GEOMETRY || selection.type == TYPE_OUTPUT)) {
        Debug::log(ERR, "[screencopy] Output {} not found??", selection.output);
        return;
    }

    if ((sharingData.frameCallback && (selection.type == TYPE_GEOMETRY || selection.type == TYPE_OUTPUT)) || (sharingData.windowFrameCallback && selection.type == TYPE_WINDOW)) {
        Debug::log(ERR, "[screencopy] tried scheduling on already scheduled cb (type {})", (int)selection.type);
        return;
    }

    if (selection.type == TYPE_GEOMETRY) {
        sharingData.frameCallback = makeShared<CCZwlrScreencopyFrameV1>(g_pPortalManager->m_sPortals.screencopy->m_sState.screencopy->sendCaptureOutputRegion(
            OVERLAYCURSOR, POUTPUT->output->resource(), selection.x, selection.y, selection.w, selection.h));
        sharingData.transform     = WL_OUTPUT_TRANSFORM_NORMAL;
    } else if (selection.type == TYPE_OUTPUT) {
        sharingData.frameCallback =
            makeShared<CCZwlrScreencopyFrameV1>(g_pPortalManager->m_sPortals.screencopy->m_sState.screencopy->sendCaptureOutput(OVERLAYCURSOR, POUTPUT->output->resource()));

        // Since Hyprland#15714, hyprland will no longer (wrongly) send transformed buffers. If the buffer size matches, let's send normal.
        // this is not perfect (180 will be wrong on old hl) but it's the best we can do
        // always fall back to new.
        const auto SIZE = sharingData.frameInfoSHM.w > 0 ? Vector2D{sc<float>(sharingData.frameInfoSHM.w), sc<float>(sharingData.frameInfoSHM.h)} :
                                                           Vector2D{sc<float>(sharingData.frameInfoDMA.w), sc<float>(sharingData.frameInfoDMA.h)};
        if (SIZE.x == POUTPUT->height && SIZE.y == POUTPUT->width)
            sharingData.transform = POUTPUT->transform;
        else
            sharingData.transform = WL_OUTPUT_TRANSFORM_NORMAL;
    } else if (selection.type == TYPE_WINDOW) {
        if (!selection.windowHandle) {
            Debug::log(ERR, "[screencopy] selected invalid window?");
            return;
        }
        sharingData.windowFrameCallback = makeShared<CCHyprlandToplevelExportFrameV1>(
            g_pPortalManager->m_sPortals.screencopy->m_sState.toplevel->sendCaptureToplevelWithWlrToplevelHandle(OVERLAYCURSOR, selection.windowHandle->resource()));
        sharingData.transform = WL_OUTPUT_TRANSFORM_NORMAL;
    } else {
        Debug::log(ERR, "[screencopy] Unsupported selection {}", (int)selection.type);
        return;
    }

    sharingData.status = FRAME_QUEUED;

    initCallbacks();
}

void CScreencopyPortal::SSession::initCallbacks() {
    if (sharingData.frameCallback) {
        sharingData.frameCallback->setBuffer([this, self = self](CCZwlrScreencopyFrameV1* r, uint32_t format, uint32_t width, uint32_t height, uint32_t stride) {
            Debug::log(TRACE, "[sc] wlrOnBuffer for {}", (void*)self.get());
            if (!self)
                return;

            sharingData.frameInfoSHM.w      = width;
            sharingData.frameInfoSHM.h      = height;
            sharingData.frameInfoSHM.fmt    = drmFourccFromSHM((wl_shm_format)format);
            sharingData.frameInfoSHM.size   = stride * height;
            sharingData.frameInfoSHM.stride = stride;

            // todo: done if ver < 3
        });
        sharingData.frameCallback->setReady([this, self = self](CCZwlrScreencopyFrameV1* r, uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec) {
            Debug::log(TRACE, "[sc] wlrOnReady for {}", (void*)self.get());
            if (!self)
                return;

            sharingData.status = FRAME_READY;

            sharingData.tvSec         = ((((uint64_t)tv_sec_hi) << 32) + (uint64_t)tv_sec_lo);
            sharingData.tvNsec        = tv_nsec;
            sharingData.tvTimestampNs = sharingData.tvSec * SPA_NSEC_PER_SEC + sharingData.tvNsec;

            Debug::log(TRACE, "[sc] frame timestamp sec: {} nsec: {} combined: {}ns", sharingData.tvSec, sharingData.tvNsec, sharingData.tvTimestampNs);

            g_pPortalManager->m_sPortals.screencopy->m_pPipewire->enqueue(this);

            if (g_pPortalManager->m_sPortals.screencopy->m_pPipewire->streamFromSession(this))
                g_pPortalManager->m_sPortals.screencopy->queueNextShareFrame(this);

            sharingData.frameCallback.reset();
        });
        sharingData.frameCallback->setFailed([this, self = self](CCZwlrScreencopyFrameV1* r) {
            Debug::log(TRACE, "[sc] wlrOnFailed for {}", (void*)self.get());
            if (!self)
                return;

            // The compositor fails a frame when the source changes size mid capture,
            // request a new one, otherwise nothing is ever queued again and the stream stalls
            const auto EXPIRED = std::move(sharingData.frameCallback);
            sharingData.status = FRAME_NONE;
            if (sharingData.copyRetries++ < MAX_RETRIES)
                Debug::log(LOG, "[sc] Frame failed, retrying ({}/{})", sharingData.copyRetries, MAX_RETRIES);
            g_pPortalManager->m_sPortals.screencopy->queueNextShareFrame(this);
        });
        sharingData.frameCallback->setDamage([this, self = self](CCZwlrScreencopyFrameV1* r, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
            Debug::log(TRACE, "[sc] wlrOnDamage for {}", (void*)self.get());
            if (!self)
                return;

            if (sharingData.damageCount > 3) {
                sharingData.damage[0] = {0, 0, sharingData.frameInfoDMA.w, sharingData.frameInfoDMA.h};
                return;
            }

            sharingData.damage[sharingData.damageCount++] = {x, y, width, height};

            Debug::log(TRACE, "[sc] wlr damage: {} {} {} {}", x, y, width, height);
        });
        sharingData.frameCallback->setLinuxDmabuf([this, self = self](CCZwlrScreencopyFrameV1* r, uint32_t format, uint32_t width, uint32_t height) {
            Debug::log(TRACE, "[sc] wlrOnDmabuf for {}", (void*)self.get());
            if (!self)
                return;

            sharingData.frameInfoDMA.w   = width;
            sharingData.frameInfoDMA.h   = height;
            sharingData.frameInfoDMA.fmt = format;
        });
        sharingData.frameCallback->setBufferDone([this, self = self](CCZwlrScreencopyFrameV1* r) {
            Debug::log(TRACE, "[sc] wlrOnBufferDone for {}", (void*)self.get());
            if (!self)
                return;

            const auto PSTREAM = g_pPortalManager->m_sPortals.screencopy->m_pPipewire->streamFromSession(this);

            if (!PSTREAM) {
                Debug::log(TRACE, "[sc] wlrOnBufferDone: no stream");
                sharingData.status = FRAME_NONE;
                sharingData.frameCallback.reset();
                return;
            }

            Debug::log(TRACE, "[sc] pw format {} size {}x{}", (int)PSTREAM->pwVideoInfo.format, PSTREAM->pwVideoInfo.size.width, PSTREAM->pwVideoInfo.size.height);
            Debug::log(TRACE, "[sc] wlr format {} size {}x{}", (int)sharingData.frameInfoSHM.fmt, sharingData.frameInfoSHM.w, sharingData.frameInfoSHM.h);
            Debug::log(TRACE, "[sc] wlr format dma {} size {}x{}", (int)sharingData.frameInfoDMA.fmt, sharingData.frameInfoDMA.w, sharingData.frameInfoDMA.h);

            const auto FMT = PSTREAM->isDMA ? sharingData.frameInfoDMA.fmt : sharingData.frameInfoSHM.fmt;
            if ((PSTREAM->pwVideoInfo.format != pwFromDrmFourcc(FMT) && PSTREAM->pwVideoInfo.format != pwStripAlpha(pwFromDrmFourcc(FMT))) ||
                (PSTREAM->pwVideoInfo.size.width != sharingData.frameInfoDMA.w || PSTREAM->pwVideoInfo.size.height != sharingData.frameInfoDMA.h)) {
                Debug::log(LOG, "[sc] Incompatible formats, renegotiate stream");
                const auto EXPIRED = std::move(sharingData.frameCallback);
                sharingData.status = FRAME_NONE;
                g_pPortalManager->m_sPortals.screencopy->m_pPipewire->updateStreamParam(PSTREAM);
                if (!sharingData.frameCallback)
                    g_pPortalManager->m_sPortals.screencopy->queueNextShareFrame(this);
                return;
            }

            if (!PSTREAM->currentPWBuffer) {
                Debug::log(TRACE, "[sc] wlrOnBufferDone: dequeue, no current buffer");
                g_pPortalManager->m_sPortals.screencopy->m_pPipewire->dequeue(this);
            }

            if (!PSTREAM->currentPWBuffer) {
                Debug::log(LOG, "[screencopy/pipewire] Out of buffers");
                sharingData.status = FRAME_NONE;
                // Renegotiating cannot produce a buffer and breaks the session:
                // pw_stream_update_params() re-enters STREAMING synchronously, so
                // pwStreamStateChange() calls startFrameCopy() and installs a new frame
                // callback. The reset() below then destroys it, leaving the session with
                // no callback and nothing queued.
                if (sharingData.copyRetries++ < MAX_RETRIES)
                    Debug::log(LOG, "[sc] Retrying screencopy ({}/{})", sharingData.copyRetries, MAX_RETRIES);
                g_pPortalManager->m_sPortals.screencopy->queueNextShareFrame(this);
                sharingData.frameCallback.reset();
                return;
            }

            sharingData.frameCallback->sendCopyWithDamage(PSTREAM->currentPWBuffer->wlBuffer->resource());
            sharingData.copyRetries = 0;

            Debug::log(TRACE, "[sc] wlr frame copied");
        });
    } else if (sharingData.windowFrameCallback) {
        sharingData.windowFrameCallback->setBuffer([this, self = self](CCHyprlandToplevelExportFrameV1* r, uint32_t format, uint32_t width, uint32_t height, uint32_t stride) {
            Debug::log(TRACE, "[sc] hlOnBuffer for {}", (void*)self.get());
            if (!self)
                return;

            sharingData.frameInfoSHM.w      = width;
            sharingData.frameInfoSHM.h      = height;
            sharingData.frameInfoSHM.fmt    = drmFourccFromSHM((wl_shm_format)format);
            sharingData.frameInfoSHM.size   = stride * height;
            sharingData.frameInfoSHM.stride = stride;

            // todo: done if ver < 3
        });
        sharingData.windowFrameCallback->setReady([this, self = self](CCHyprlandToplevelExportFrameV1* r, uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec) {
            Debug::log(TRACE, "[sc] hlOnReady for {}", (void*)self.get());
            if (!self)
                return;

            sharingData.status = FRAME_READY;

            sharingData.tvSec         = ((((uint64_t)tv_sec_hi) << 32) + (uint64_t)tv_sec_lo);
            sharingData.tvNsec        = tv_nsec;
            sharingData.tvTimestampNs = sharingData.tvSec * SPA_NSEC_PER_SEC + sharingData.tvNsec;

            Debug::log(TRACE, "[sc] frame timestamp sec: {} nsec: {} combined: {}ns", sharingData.tvSec, sharingData.tvNsec, sharingData.tvTimestampNs);

            g_pPortalManager->m_sPortals.screencopy->m_pPipewire->enqueue(this);

            if (g_pPortalManager->m_sPortals.screencopy->m_pPipewire->streamFromSession(this))
                g_pPortalManager->m_sPortals.screencopy->queueNextShareFrame(this);

            sharingData.windowFrameCallback.reset();
        });
        sharingData.windowFrameCallback->setFailed([this, self = self](CCHyprlandToplevelExportFrameV1* r) {
            Debug::log(TRACE, "[sc] hlOnFailed for {}", (void*)self.get());
            if (!self)
                return;

            // The compositor fails a frame when the source changes size mid capture,
            // request a new one, otherwise nothing is ever queued again and the stream stalls
            const auto EXPIRED = std::move(sharingData.windowFrameCallback);
            sharingData.status = FRAME_NONE;
            if (sharingData.copyRetries++ < MAX_RETRIES)
                Debug::log(LOG, "[sc] Frame failed, retrying ({}/{})", sharingData.copyRetries, MAX_RETRIES);
            g_pPortalManager->m_sPortals.screencopy->queueNextShareFrame(this);
        });
        sharingData.windowFrameCallback->setDamage([this, self = self](CCHyprlandToplevelExportFrameV1* r, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
            Debug::log(TRACE, "[sc] hlOnDamage for {}", (void*)self.get());
            if (!self)
                return;

            if (sharingData.damageCount > 3) {
                sharingData.damage[0] = {0, 0, sharingData.frameInfoDMA.w, sharingData.frameInfoDMA.h};
                return;
            }

            sharingData.damage[sharingData.damageCount++] = {x, y, width, height};

            Debug::log(TRACE, "[sc] hl damage: {} {} {} {}", x, y, width, height);
        });
        sharingData.windowFrameCallback->setLinuxDmabuf([this, self = self](CCHyprlandToplevelExportFrameV1* r, uint32_t format, uint32_t width, uint32_t height) {
            Debug::log(TRACE, "[sc] hlOnDmabuf for {}", (void*)self.get());
            if (!self)
                return;

            sharingData.frameInfoDMA.w   = width;
            sharingData.frameInfoDMA.h   = height;
            sharingData.frameInfoDMA.fmt = format;
        });
        sharingData.windowFrameCallback->setBufferDone([this, self = self](CCHyprlandToplevelExportFrameV1* r) {
            Debug::log(TRACE, "[sc] hlOnBufferDone for {}", (void*)self.get());
            if (!self)
                return;

            const auto PSTREAM = g_pPortalManager->m_sPortals.screencopy->m_pPipewire->streamFromSession(this);

            if (!PSTREAM) {
                Debug::log(TRACE, "[sc] hlOnBufferDone: no stream");
                sharingData.status = FRAME_NONE;
                sharingData.windowFrameCallback.reset();
                return;
            }

            Debug::log(TRACE, "[sc] pw format {} size {}x{}", (int)PSTREAM->pwVideoInfo.format, PSTREAM->pwVideoInfo.size.width, PSTREAM->pwVideoInfo.size.height);
            Debug::log(TRACE, "[sc] hl format {} size {}x{}", (int)sharingData.frameInfoSHM.fmt, sharingData.frameInfoSHM.w, sharingData.frameInfoSHM.h);
            Debug::log(TRACE, "[sc] hl format dma {} size {}x{}", (int)sharingData.frameInfoDMA.fmt, sharingData.frameInfoDMA.w, sharingData.frameInfoDMA.h);

            const auto FMT = PSTREAM->isDMA ? sharingData.frameInfoDMA.fmt : sharingData.frameInfoSHM.fmt;
            if ((PSTREAM->pwVideoInfo.format != pwFromDrmFourcc(FMT) && PSTREAM->pwVideoInfo.format != pwStripAlpha(pwFromDrmFourcc(FMT))) ||
                (PSTREAM->pwVideoInfo.size.width != sharingData.frameInfoDMA.w || PSTREAM->pwVideoInfo.size.height != sharingData.frameInfoDMA.h)) {
                Debug::log(LOG, "[sc] Incompatible formats, renegotiate stream");
                const auto EXPIRED = std::move(sharingData.windowFrameCallback);
                sharingData.status = FRAME_NONE;
                g_pPortalManager->m_sPortals.screencopy->m_pPipewire->updateStreamParam(PSTREAM);
                if (!sharingData.windowFrameCallback)
                    g_pPortalManager->m_sPortals.screencopy->queueNextShareFrame(this);
                return;
            }

            if (!PSTREAM->currentPWBuffer) {
                Debug::log(TRACE, "[sc] hlOnBufferDone: dequeue, no current buffer");
                g_pPortalManager->m_sPortals.screencopy->m_pPipewire->dequeue(this);
            }

            if (!PSTREAM->currentPWBuffer) {
                Debug::log(LOG, "[screencopy/pipewire] Out of buffers");
                sharingData.status = FRAME_NONE;
                // Renegotiating cannot produce a buffer and breaks the session:
                // pw_stream_update_params() re-enters STREAMING synchronously, so
                // pwStreamStateChange() calls startFrameCopy() and installs a new frame
                // callback. The reset() below then destroys it, leaving the session with
                // no callback and nothing queued.
                if (sharingData.copyRetries++ < MAX_RETRIES)
                    Debug::log(LOG, "[sc] Retrying screencopy ({}/{})", sharingData.copyRetries, MAX_RETRIES);
                g_pPortalManager->m_sPortals.screencopy->queueNextShareFrame(this);
                sharingData.windowFrameCallback.reset();
                return;
            }

            sharingData.windowFrameCallback->sendCopy(PSTREAM->currentPWBuffer->wlBuffer->resource(), false);
            sharingData.copyRetries = 0;

            Debug::log(TRACE, "[sc] hl frame copied");
        });
    }
}

void CScreencopyPortal::queueNextShareFrame(CScreencopyPortal::SSession* pSession) {
    const auto PSTREAM = m_pPipewire->streamFromSession(pSession);

    if (PSTREAM && !PSTREAM->streamState)
        return;

    auto&        data   = pSession->sharingData;
    const double PERIOD = 1000.0 / std::max(data.framerate, 1u);
    double       delay  = std::max(PERIOD, 6.0);

    if (data.status == FRAME_READY) {
        // Pictures are due at a fixed rhythm counted from the screen's own times, so that neither
        // the copy nor a late timer shifts the following ones.
        const double SHOWN = data.tvTimestampNs / 1e6;
        data.nextDueMs     = std::max(data.nextDueMs, SHOWN - PERIOD) + PERIOD;

        float refresh = 60.F;
        for (const auto& output : g_pPortalManager->getAllOutputs())
            refresh = std::max(refresh, output->refreshRate);

        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        // Asking half a refresh early gets the refresh nearest to the due time.
        delay = std::clamp(data.nextDueMs - 500.0 / refresh - SPA_TIMESPEC_TO_NSEC(&now) / 1e6, 0.0, PERIOD);
        Debug::log(TRACE, "[screencopy] next frame at {} fps in {:.2f}ms", data.framerate, delay);
    }

    g_pPortalManager->addTimer({(float)delay, [pSession]() { g_pPortalManager->m_sPortals.screencopy->startFrameCopy(pSession); }});
}

bool CScreencopyPortal::hasToplevelCapabilities() {
    return !!m_sState.toplevel;
}

CScreencopyPortal::SSession* CScreencopyPortal::getSession(sdbus::ObjectPath& path) {
    for (auto& s : m_vSessions) {
        if (s->sessionHandle == path)
            return s.get();
    }

    return nullptr;
}

CScreencopyPortal::CScreencopyPortal(SP<CCZwlrScreencopyManagerV1> mgr) {
    m_pObject = sdbus::createObject(*g_pPortalManager->getConnection(), OBJECT_PATH);

    m_pObject
        ->addVTable(sdbus::registerMethod("CreateSession")
                        .implementedAs([this](sdbus::ObjectPath o1, sdbus::ObjectPath o2, std::string s1, std::unordered_map<std::string, sdbus::Variant> m1) {
                            return onCreateSession(o1, o2, s1, m1);
                        }),
                    sdbus::registerMethod("SelectSources")
                        .implementedAs([this](sdbus::ObjectPath o1, sdbus::ObjectPath o2, std::string s1, std::unordered_map<std::string, sdbus::Variant> m1) {
                            return onSelectSources(o1, o2, s1, m1);
                        }),
                    sdbus::registerMethod("Start").implementedAs([this](sdbus::ObjectPath o1, sdbus::ObjectPath o2, std::string s1, std::string s2,
                                                                        std::unordered_map<std::string, sdbus::Variant> m1) { return onStart(o1, o2, s1, s2, m1); }),
                    sdbus::registerProperty("AvailableSourceTypes").withGetter([]() { return uint32_t{VIRTUAL | MONITOR | WINDOW}; }),
                    sdbus::registerProperty("AvailableCursorModes").withGetter([]() { return uint32_t{HIDDEN | EMBEDDED} | (CPointerCapture::supported() ? METADATA : 0); }),
                    sdbus::registerProperty("version").withGetter([]() { return uint32_t{6}; }))
        .forInterface(INTERFACE_NAME);

    m_sState.screencopy = mgr;
    m_pPipewire         = std::make_unique<CPipewireConnection>();

    Debug::log(LOG, "[screencopy] init successful");
}

void CScreencopyPortal::closeWindowSessions(const SP<CCZwlrForeignToplevelHandleV1>& handle) {
    for (auto& session : m_vSessions) {
        if (!session->session || session->selection.type != TYPE_WINDOW || session->selection.windowHandle != handle)
            continue;

        // A pending Start can dispatch the close event while waiting for the format.
        session->selection.windowHandle.reset();
        closeDBusSession(*session->session, true);
    }
}

void CScreencopyPortal::shutdown() {
    if (!m_pPipewire)
        return;

    // PipeWire teardown invokes callbacks that require this portal and its sessions.
    for (auto& session : m_vSessions) {
        m_pPipewire->removeSessionFrameCallbacks(session.get());
        m_pPipewire->destroyStream(session.get());
    }
    m_pPipewire.reset();
    m_vSessions.clear();
}

void CScreencopyPortal::appendToplevelExport(SP<CCHyprlandToplevelExportManagerV1> proto) {
    m_sState.toplevel = proto;

    Debug::log(LOG, "[screencopy] Registered for toplevel export");
}

bool CPipewireConnection::good() {
    return m_pContext && m_pCore;
}

CPipewireConnection::CPipewireConnection() {
    m_pContext = pw_context_new(g_pPortalManager->m_sPipewire.loop, nullptr, 0);

    if (!m_pContext) {
        Debug::log(ERR, "[pipewire] pw didn't allow for a context");
        return;
    }

    m_pCore = pw_context_connect(m_pContext, nullptr, 0);

    if (!m_pCore) {
        Debug::log(ERR, "[pipewire] pw didn't allow for a context connection");
        return;
    }

    Debug::log(LOG, "[pipewire] connected");
}

void CPipewireConnection::removeSessionFrameCallbacks(CScreencopyPortal::SSession* pSession) {
    Debug::log(TRACE, "[pipewire] removeSessionFrameCallbacks called");

    pSession->sharingData.frameCallback.reset();
    pSession->sharingData.windowFrameCallback.reset();

    pSession->sharingData.windowFrameCallback = nullptr;
    pSession->sharingData.frameCallback       = nullptr;

    pSession->sharingData.status = FRAME_NONE;
}

CPipewireConnection::~CPipewireConnection() {
    if (m_pCore)
        pw_core_disconnect(m_pCore);
    if (m_pContext)
        pw_context_destroy(m_pContext);
}

// --------------- Pipewire Stream Handlers --------------- //

static uint64_t readObjectSerial(pw_stream* stream) {
    const pw_properties* props = pw_stream_get_properties(stream);
    if (!props)
        return 0;
    const char* serial_str = pw_properties_get(props, PW_KEY_OBJECT_SERIAL);
    if (!serial_str)
        return 0;
    char* end  = nullptr;
    errno      = 0;
    uint64_t s = std::strtoull(serial_str, &end, 10);
    if (errno != 0 || end == serial_str)
        return 0;
    return s;
}

static void pwStreamStateChange(void* data, pw_stream_state old, pw_stream_state state, const char* error) {
    const auto PSTREAM = (CPipewireConnection::SPWStream*)data;

    PSTREAM->pSession->sharingData.nodeID         = pw_stream_get_node_id(PSTREAM->stream);
    PSTREAM->pSession->sharingData.pipewireSerial = readObjectSerial(PSTREAM->stream);

    Debug::log(TRACE, "[pw] pwStreamStateChange on {} from {} to {}, node id {} serial {}", (void*)PSTREAM, pw_stream_state_as_string(old), pw_stream_state_as_string(state),
               PSTREAM->pSession->sharingData.nodeID, PSTREAM->pSession->sharingData.pipewireSerial);

    if (PSTREAM->pSession->recorder)
        PSTREAM->pSession->recorder->sendHold(state != PW_STREAM_STATE_STREAMING);

    switch (state) {
        case PW_STREAM_STATE_STREAMING:
            PSTREAM->streamState = true;
            if (PSTREAM->pSession->sharingData.status == FRAME_NONE)
                g_pPortalManager->m_sPortals.screencopy->startFrameCopy(PSTREAM->pSession);
            else {
                g_pPortalManager->m_sPortals.screencopy->m_pPipewire->removeSessionFrameCallbacks(PSTREAM->pSession);
                g_pPortalManager->m_sPortals.screencopy->startFrameCopy(PSTREAM->pSession);
            }
            break;
        default: {
            PSTREAM->streamState = false;
            g_pPortalManager->m_sPortals.screencopy->m_pPipewire->removeSessionFrameCallbacks(PSTREAM->pSession);
            break;
        }
    }

    if (state == PW_STREAM_STATE_UNCONNECTED) {
        g_pPortalManager->m_sPortals.screencopy->m_pPipewire->removeSessionFrameCallbacks(PSTREAM->pSession);
        g_pPortalManager->m_sPortals.screencopy->m_pPipewire->destroyStream(PSTREAM->pSession);
    }
}

static constexpr int pointerMetaSize(int side) {
    return sizeof(spa_meta_cursor) + sizeof(spa_meta_bitmap) + side * side * 4;
}

static void pwStreamParamChanged(void* data, uint32_t id, const spa_pod* param) {
    const auto PSTREAM = (CPipewireConnection::SPWStream*)data;

    Debug::log(TRACE, "[pw] pwStreamParamChanged on {}", (void*)PSTREAM);

    if (id != SPA_PARAM_Format || !param) {
        Debug::log(TRACE, "[pw] invalid call in pwStreamParamChanged");
        return;
    }

    spa_pod_dynamic_builder dynBuilder[3];
    const spa_pod*          params[5];
    uint8_t                 params_buffer[3][1024];

    spa_pod_dynamic_builder_init(&dynBuilder[0], params_buffer[0], sizeof(params_buffer[0]), 2048);
    spa_pod_dynamic_builder_init(&dynBuilder[1], params_buffer[1], sizeof(params_buffer[1]), 2048);
    spa_pod_dynamic_builder_init(&dynBuilder[2], params_buffer[2], sizeof(params_buffer[2]), 2048);

    spa_format_video_raw_parse(param, &PSTREAM->pwVideoInfo);
    Debug::log(TRACE, "[pw] Framerate: {}/{}", PSTREAM->pwVideoInfo.max_framerate.num, PSTREAM->pwVideoInfo.max_framerate.denom);
    PSTREAM->pSession->sharingData.framerate = PSTREAM->pwVideoInfo.max_framerate.num / PSTREAM->pwVideoInfo.max_framerate.denom;

    uint32_t                   data_type = 1 << SPA_DATA_MemFd;

    const struct spa_pod_prop* prop_modifier;
    if ((prop_modifier = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier))) {
        Debug::log(TRACE, "[pipewire] pw requested dmabuf");
        PSTREAM->isDMA = true;
        data_type      = 1 << SPA_DATA_DmaBuf;

        RASSERT(PSTREAM->pwVideoInfo.format == pwFromDrmFourcc(PSTREAM->pSession->sharingData.frameInfoDMA.fmt), "invalid format in dma pw param change");

        if ((prop_modifier->flags & SPA_POD_PROP_FLAG_DONT_FIXATE) > 0) {
            Debug::log(TRACE, "[pw] don't fixate");

            if (++PSTREAM->dmaBufRetries > MAX_DMABUF_RETRIES) {
                Debug::log(ERR, "[pw] DMA-BUF fixation failed after {} attempts, falling back to SHM", PSTREAM->dmaBufRetries - 1);
                PSTREAM->dmaBufFailed = true;
                g_pPortalManager->m_sPortals.screencopy->m_pPipewire->updateStreamParam(PSTREAM);
                spa_pod_dynamic_builder_clean(&dynBuilder[0]);
                spa_pod_dynamic_builder_clean(&dynBuilder[1]);
                spa_pod_dynamic_builder_clean(&dynBuilder[2]);
                return;
            }

            const spa_pod* pod_modifier = &prop_modifier->value;

            uint32_t       n_modifiers = SPA_POD_CHOICE_N_VALUES(pod_modifier) - 1;
            uint64_t*      modifiers   = (uint64_t*)SPA_POD_CHOICE_VALUES(pod_modifier);
            modifiers++;
            uint32_t         flags = GBM_BO_USE_RENDERING;
            uint64_t         modifier;
            uint32_t         n_params;
            spa_pod_builder* builder[2] = {&dynBuilder[0].b, &dynBuilder[1].b};

            gbm_bo*          bo =
                gbm_bo_create_with_modifiers2(g_pPortalManager->m_sWaylandConnection.gbmDevice, PSTREAM->pSession->sharingData.frameInfoDMA.w,
                                              PSTREAM->pSession->sharingData.frameInfoDMA.h, PSTREAM->pSession->sharingData.frameInfoDMA.fmt, modifiers, n_modifiers, flags);
            if (bo) {
                modifier = gbm_bo_get_modifier(bo);
                gbm_bo_destroy(bo);
                goto fixate_format;
            }

            Debug::log(TRACE, "[pw] unable to allocate a dmabuf with modifiers. Falling back to the old api");
            for (uint32_t i = 0; i < n_modifiers; i++) {
                switch (modifiers[i]) {
                    case DRM_FORMAT_MOD_INVALID:
                        flags =
                            GBM_BO_USE_RENDERING; // ;cast->ctx->state->config->screencast_conf.force_mod_linear ? GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR : GBM_BO_USE_RENDERING;
                        break;
                    case DRM_FORMAT_MOD_LINEAR: flags = GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR; break;
                    default: continue;
                }
                bo = gbm_bo_create(g_pPortalManager->m_sWaylandConnection.gbmDevice, PSTREAM->pSession->sharingData.frameInfoDMA.w, PSTREAM->pSession->sharingData.frameInfoDMA.h,
                                   PSTREAM->pSession->sharingData.frameInfoDMA.fmt, flags);
                if (bo) {
                    modifier = gbm_bo_get_modifier(bo);
                    gbm_bo_destroy(bo);
                    goto fixate_format;
                }
            }

            Debug::log(ERR, "[pw] failed to alloc dma");
            PSTREAM->dmaBufFailed = true;
            g_pPortalManager->m_sPortals.screencopy->m_pPipewire->updateStreamParam(PSTREAM);
            spa_pod_dynamic_builder_clean(&dynBuilder[0]);
            spa_pod_dynamic_builder_clean(&dynBuilder[1]);
            spa_pod_dynamic_builder_clean(&dynBuilder[2]);
            return;

        fixate_format:
            params[0] = fixate_format(&dynBuilder[2].b, pwFromDrmFourcc(PSTREAM->pSession->sharingData.frameInfoDMA.fmt), PSTREAM->pSession->sharingData.frameInfoDMA.w,
                                      PSTREAM->pSession->sharingData.frameInfoDMA.h, PSTREAM->pSession->sharingData.framerate, &modifier);

            n_params = g_pPortalManager->m_sPortals.screencopy->m_pPipewire->buildFormatsFor(builder, &params[1], PSTREAM);
            n_params++;

            pw_stream_update_params(PSTREAM->stream, params, n_params);
            spa_pod_dynamic_builder_clean(&dynBuilder[0]);
            spa_pod_dynamic_builder_clean(&dynBuilder[1]);
            spa_pod_dynamic_builder_clean(&dynBuilder[2]);

            Debug::log(TRACE, "[pw] Format fixated:");
            Debug::log(TRACE, "[pw]  | buffer_type {}", "DMA (No fixate)");
            Debug::log(TRACE, "[pw]  | format: {}", (int)PSTREAM->pwVideoInfo.format);
            Debug::log(TRACE, "[pw]  | modifier: {}", PSTREAM->pwVideoInfo.modifier);
            Debug::log(TRACE, "[pw]  | size: {}x{}", PSTREAM->pwVideoInfo.size.width, PSTREAM->pwVideoInfo.size.height);
            Debug::log(TRACE, "[pw]  | framerate {}", PSTREAM->pSession->sharingData.framerate);

            return;
        }
    }

    Debug::log(TRACE, "[pw] Format renegotiated:");
    Debug::log(TRACE, "[pw]  | buffer_type {}", PSTREAM->isDMA ? "DMA" : "SHM");
    Debug::log(TRACE, "[pw]  | format: {}", (int)PSTREAM->pwVideoInfo.format);
    Debug::log(TRACE, "[pw]  | modifier: {}", PSTREAM->pwVideoInfo.modifier);
    Debug::log(TRACE, "[pw]  | size: {}x{}", PSTREAM->pwVideoInfo.size.width, PSTREAM->pwVideoInfo.size.height);
    Debug::log(TRACE, "[pw]  | framerate {}", PSTREAM->pSession->sharingData.framerate);

    uint32_t blocks = 1;
    uint32_t size   = PSTREAM->pSession->sharingData.frameInfoSHM.size;
    uint32_t stride = PSTREAM->pSession->sharingData.frameInfoSHM.stride;

    if (data_type == (1 << SPA_DATA_DmaBuf)) {
        // Unused for dma buf, set to 0 to exclude them from the buffer
        size   = 0;
        stride = 0;

        if (PSTREAM->pwVideoInfo.modifier != DRM_FORMAT_MOD_INVALID) {
            const int PLANES = gbm_device_get_format_modifier_plane_count(g_pPortalManager->m_sWaylandConnection.gbmDevice,
                                                                          PSTREAM->pSession->sharingData.frameInfoDMA.fmt, PSTREAM->pwVideoInfo.modifier);
            if (PLANES > 0)
                blocks = PLANES;
            else
                Debug::log(WARN, "[pw] gbm doesn't know the plane count of fmt {} mod {}, assuming 1", PSTREAM->pSession->sharingData.frameInfoDMA.fmt,
                           PSTREAM->pwVideoInfo.modifier);
        }
    }

    Debug::log(TRACE, "[pw]  | blocks {}", blocks);

    params[0] = build_buffer(&dynBuilder[0].b, blocks, size, stride, data_type);

    params[1] = (const spa_pod*)spa_pod_builder_add_object(&dynBuilder[1].b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
                                                           SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));

    params[2] = (const spa_pod*)spa_pod_builder_add_object(&dynBuilder[1].b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoTransform),
                                                           SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_videotransform)));

    params[3] = (const spa_pod*)spa_pod_builder_add_object(
        &dynBuilder[2].b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoDamage), SPA_PARAM_META_size,
        SPA_POD_CHOICE_RANGE_Int(sizeof(struct spa_meta_region) * 4, sizeof(struct spa_meta_region) * 1, sizeof(struct spa_meta_region) * 4));

    params[4] = (const spa_pod*)spa_pod_builder_add_object(&dynBuilder[2].b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
                                                           SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(pointerMetaSize(256), pointerMetaSize(1), pointerMetaSize(1024)));

    pw_stream_update_params(PSTREAM->stream, params, PSTREAM->pSession->pointer ? 5 : 4);
    spa_pod_dynamic_builder_clean(&dynBuilder[0]);
    spa_pod_dynamic_builder_clean(&dynBuilder[1]);
    spa_pod_dynamic_builder_clean(&dynBuilder[2]);
}

// clients have implemented to check chunk->size if the buffer is valid instead
// of using the flags. Until they are patched we should use some arbitrary value.
static uint32_t chunkSize(const SBuffer& buffer, uint32_t plane) {
    if (plane >= (uint32_t)buffer.planeCount)
        return 0;
    if (buffer.isDMABUF && buffer.size[plane] == 0)
        return 9; // This was choosen by a fair d20.
    return buffer.size[plane];
}

static void pwStreamAddBuffer(void* data, pw_buffer* buffer) {
    const auto PSTREAM = (CPipewireConnection::SPWStream*)data;

    Debug::log(TRACE, "[pw] pwStreamAddBuffer with {} on {}", (void*)buffer, (void*)PSTREAM);

    spa_data*     spaData = buffer->buffer->datas;
    spa_data_type type;
    uint32_t      flags = SPA_DATA_FLAG_READABLE;

    if ((spaData[0].type & (1u << SPA_DATA_MemFd)) > 0) {
        type = SPA_DATA_MemFd;
#ifdef SPA_DATA_FLAG_MAPPABLE
        flags = flags | SPA_DATA_FLAG_MAPPABLE;
#endif
        Debug::log(WARN, "[pipewire] Asked for a wl_shm buffer which is legacy.");
    } else if ((spaData[0].type & (1u << SPA_DATA_DmaBuf)) > 0) {
        type = SPA_DATA_DmaBuf;
    } else {
        Debug::log(ERR, "[pipewire] wrong format in addbuffer");
        return;
    }

    auto newBuffer = g_pPortalManager->m_sPortals.screencopy->m_pPipewire->createBuffer(PSTREAM, type == SPA_DATA_DmaBuf);

    if (!newBuffer) {
        Debug::log(ERR, "[pw] createBuffer failed in addbuffer");
        return;
    }

    const auto PBUFFER = PSTREAM->buffers.emplace_back(std::move(newBuffer)).get();

    PBUFFER->pwBuffer = buffer;
    buffer->user_data = PBUFFER;

    Debug::log(TRACE, "[pw] buffer datas {}, buffer planes {}", buffer->buffer->n_datas, PBUFFER->planeCount);

    // the bo we got may not have the plane count we negotiated blocks for. never touch more spa_datas
    // than we have planes for, the rest of PBUFFER's plane arrays is uninitialized.
    const uint32_t PLANES = std::min(buffer->buffer->n_datas, (uint32_t)PBUFFER->planeCount);

    if (PLANES != buffer->buffer->n_datas)
        Debug::log(ERR, "[pw] plane count mismatch: pw wants {} blocks, buffer has {} planes. Frames will be corrupt.", buffer->buffer->n_datas, PBUFFER->planeCount);

    for (uint32_t plane = 0; plane < PLANES; plane++) {
        spaData[plane].type          = type;
        spaData[plane].maxsize       = PBUFFER->size[plane];
        spaData[plane].mapoffset     = 0;
        spaData[plane].chunk->size   = chunkSize(*PBUFFER, plane);
        spaData[plane].chunk->stride = PBUFFER->stride[plane];
        spaData[plane].chunk->offset = PBUFFER->offset[plane];
        spaData[plane].flags         = flags;
        spaData[plane].fd            = PBUFFER->fd[plane];
        spaData[plane].data          = NULL;
    }

    for (uint32_t plane = PLANES; plane < buffer->buffer->n_datas; plane++) {
        spaData[plane].type      = type;
        spaData[plane].fd        = -1;
        spaData[plane].data      = NULL;
        spaData[plane].maxsize   = 0;
        spaData[plane].mapoffset = 0;
    }
}

static void pwStreamRemoveBuffer(void* data, pw_buffer* buffer) {
    const auto PSTREAM = (CPipewireConnection::SPWStream*)data;
    const auto PBUFFER = (SBuffer*)buffer->user_data;

    Debug::log(TRACE, "[pw] pwStreamRemoveBuffer with {} on {}", (void*)buffer, (void*)PSTREAM);

    if (!PBUFFER)
        return;

    if (PSTREAM->currentPWBuffer == PBUFFER)
        PSTREAM->currentPWBuffer = nullptr;

    if (PBUFFER->isDMABUF)
        gbm_bo_destroy(PBUFFER->bo);

    PBUFFER->wlBuffer.reset();
    for (int plane = 0; plane < PBUFFER->planeCount; plane++) {
        close(PBUFFER->fd[plane]);
    }

    for (uint32_t plane = 0; plane < buffer->buffer->n_datas; plane++) {
        buffer->buffer->datas[plane].fd = -1;
    }

    std::erase_if(PSTREAM->buffers, [&](const auto& other) { return other.get() == PBUFFER; });

    buffer->user_data = nullptr;
}

static const pw_stream_events pwStreamEvents = {
    .version       = PW_VERSION_STREAM_EVENTS,
    .state_changed = pwStreamStateChange,
    .param_changed = pwStreamParamChanged,
    .add_buffer    = pwStreamAddBuffer,
    .remove_buffer = pwStreamRemoveBuffer,
};

// ------------------------------------------------------- //

void CPipewireConnection::createStream(CScreencopyPortal::SSession* pSession) {
    const auto PSTREAM = m_vStreams.emplace_back(std::make_unique<SPWStream>(pSession)).get();

    pw_loop_enter(g_pPortalManager->m_sPipewire.loop);

    uint8_t                 buffer[2][1024];
    spa_pod_dynamic_builder dynBuilder[2];
    spa_pod_dynamic_builder_init(&dynBuilder[0], buffer[0], sizeof(buffer[0]), 2048);
    spa_pod_dynamic_builder_init(&dynBuilder[1], buffer[1], sizeof(buffer[1]), 2048);

    const std::string NAME = getRandName("xdph-streaming-");

    PSTREAM->stream = pw_stream_new(m_pCore, NAME.c_str(), pw_properties_new(PW_KEY_MEDIA_CLASS, "Video/Source", nullptr));

    Debug::log(TRACE, "[pw] New stream name {}", NAME);

    if (!PSTREAM->stream) {
        Debug::log(ERR, "[pipewire] refused to create stream");
        g_pPortalManager->terminate();
        return;
    }

    spa_pod_builder* builder[2] = {&dynBuilder[0].b, &dynBuilder[1].b};
    const spa_pod*   params[2];
    const auto       PARAMCOUNT = buildFormatsFor(builder, params, PSTREAM);

    spa_pod_dynamic_builder_clean(&dynBuilder[0]);
    spa_pod_dynamic_builder_clean(&dynBuilder[1]);

    pw_stream_add_listener(PSTREAM->stream, &PSTREAM->streamListener, &pwStreamEvents, PSTREAM);

    pw_stream_connect(PSTREAM->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, (pw_stream_flags)(PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_ALLOC_BUFFERS), params, PARAMCOUNT);

    pSession->sharingData.nodeID         = pw_stream_get_node_id(PSTREAM->stream);
    pSession->sharingData.pipewireSerial = readObjectSerial(PSTREAM->stream);

    Debug::log(TRACE, "[pw] Stream got nodeid {} serial {}", pSession->sharingData.nodeID, pSession->sharingData.pipewireSerial);
}

void CPipewireConnection::destroyStream(CScreencopyPortal::SSession* pSession) {
    // Disconnecting the stream can cause reentrance to this function.
    if (pSession->sharingData.active == false)
        return;
    pSession->sharingData.active = false;
    pSession->pointer.reset();
    pSession->recorder.reset();

    const auto PSTREAM = streamFromSession(pSession);

    if (!PSTREAM || !PSTREAM->stream)
        return;

    if (!PSTREAM->buffers.empty()) {
        std::vector<SBuffer*> bufs;

        for (auto& b : PSTREAM->buffers) {
            bufs.push_back(b.get());
        }

        for (auto& b : bufs) {
            pwStreamRemoveBuffer(PSTREAM, b->pwBuffer);
        }
    }

    pw_stream_flush(PSTREAM->stream, false);
    pw_stream_disconnect(PSTREAM->stream);
    pw_stream_destroy(PSTREAM->stream);

    std::erase_if(m_vStreams, [&](const auto& other) { return other.get() == PSTREAM; });
}

static bool wlr_query_dmabuf_modifiers(uint32_t drm_format, uint32_t num_modifiers, uint64_t* modifiers, uint32_t* max_modifiers) {
    if (g_pPortalManager->m_vDMABUFMods.empty())
        return false;

    if (num_modifiers == 0) {
        *max_modifiers = 0;
        for (auto& mod : g_pPortalManager->m_vDMABUFMods) {
            if (mod.fourcc == drm_format &&
                (mod.mod == DRM_FORMAT_MOD_INVALID || gbm_device_get_format_modifier_plane_count(g_pPortalManager->m_sWaylandConnection.gbmDevice, mod.fourcc, mod.mod) > 0))
                (*max_modifiers)++;
        }
        return true;
    }

    size_t i = 0;
    for (const auto& mod : g_pPortalManager->m_vDMABUFMods) {
        if (i >= num_modifiers)
            break;

        if (mod.fourcc == drm_format &&
            (mod.mod == DRM_FORMAT_MOD_INVALID || gbm_device_get_format_modifier_plane_count(g_pPortalManager->m_sWaylandConnection.gbmDevice, mod.fourcc, mod.mod) > 0)) {
            modifiers[i] = mod.mod;
            ++i;
        }
    }

    *max_modifiers = num_modifiers;
    return true;
}

static bool build_modifierlist(CPipewireConnection::SPWStream* stream, uint32_t drm_format, uint64_t** modifiers, uint32_t* modifier_count) {
    if (!wlr_query_dmabuf_modifiers(drm_format, 0, nullptr, modifier_count)) {
        *modifiers      = NULL;
        *modifier_count = 0;
        return false;
    }
    if (*modifier_count == 0) {
        Debug::log(ERR, "[pw] build_modifierlist: no mods");
        *modifiers = NULL;
        return true;
    }
    *modifiers = (uint64_t*)calloc(*modifier_count, sizeof(uint64_t));
    bool ret   = wlr_query_dmabuf_modifiers(drm_format, *modifier_count, *modifiers, modifier_count);
    Debug::log(TRACE, "[pw] build_modifierlist: count {}", *modifier_count);
    return ret;
}

uint32_t CPipewireConnection::buildFormatsFor(spa_pod_builder* b[2], const spa_pod* params[2], CPipewireConnection::SPWStream* stream) {
    uint32_t            paramCount = 0;
    uint32_t            modCount   = 0;
    uint64_t*           modifiers  = nullptr;

    static auto* const* PFORCESHM = (Hyprlang::INT* const*)g_pPortalManager->m_sConfig.config->getConfigValuePtr("screencopy:force_shm")->getDataStaticPtr();
    const bool          forceSHM  = **PFORCESHM || stream->dmaBufFailed;

    if (!forceSHM && build_modifierlist(stream, stream->pSession->sharingData.frameInfoDMA.fmt, &modifiers, &modCount) && modCount > 0) {
        Debug::log(LOG, "[pw] Building modifiers for dma");

        paramCount = 2;
        params[0]  = build_format(b[0], pwFromDrmFourcc(stream->pSession->sharingData.frameInfoDMA.fmt), stream->pSession->sharingData.frameInfoDMA.w,
                                  stream->pSession->sharingData.frameInfoDMA.h, stream->pSession->sharingData.framerate, modifiers, modCount);
        assert(params[0] != NULL);
        params[1] = build_format(b[1], pwFromDrmFourcc(stream->pSession->sharingData.frameInfoSHM.fmt), stream->pSession->sharingData.frameInfoSHM.w,
                                 stream->pSession->sharingData.frameInfoSHM.h, stream->pSession->sharingData.framerate, NULL, 0);
        assert(params[1] != NULL);
    } else {
        if (stream->dmaBufFailed)
            Debug::log(WARN, "[pw] DMA-BUF allocation failed, falling back to SHM");
        else if (forceSHM)
            Debug::log(LOG, "[pw] DMA-BUF disabled (force_shm), using SHM only");
        else
            Debug::log(LOG, "[pw] Building modifiers for shm");

        paramCount = 1;
        params[0]  = build_format(b[0], pwFromDrmFourcc(stream->pSession->sharingData.frameInfoSHM.fmt), stream->pSession->sharingData.frameInfoSHM.w,
                                  stream->pSession->sharingData.frameInfoSHM.h, stream->pSession->sharingData.framerate, NULL, 0);
    }

    if (modifiers)
        free(modifiers);

    return paramCount;
}

bool CPipewireConnection::buildModListFor(CPipewireConnection::SPWStream* stream, uint32_t drmFmt, uint64_t** mods, uint32_t* modCount) {
    return true;
}

CPipewireConnection::SPWStream* CPipewireConnection::streamFromSession(CScreencopyPortal::SSession* pSession) {
    for (auto& s : m_vStreams) {
        if (s->pSession == pSession)
            return s.get();
    }
    return nullptr;
}

void CPipewireConnection::enqueue(CScreencopyPortal::SSession* pSession) {
    const auto PSTREAM = streamFromSession(pSession);

    if (!PSTREAM) {
        Debug::log(ERR, "[pw] Attempted enqueue on invalid session??");
        return;
    }

    Debug::log(TRACE, "[pw] enqueue on {}", (void*)PSTREAM);

    if (!PSTREAM->currentPWBuffer) {
        Debug::log(ERR, "[pipewire] no buffer in enqueue");
        return;
    }

    spa_buffer* spaBuf  = PSTREAM->currentPWBuffer->pwBuffer->buffer;
    const bool  CORRUPT = PSTREAM->pSession->sharingData.status != FRAME_READY;
    if (CORRUPT)
        Debug::log(TRACE, "[pw] buffer corrupt");

    Debug::log(TRACE, "[pw] Enqueue data:");

    spa_meta_header* header = (spa_meta_header*)spa_buffer_find_meta_data(spaBuf, SPA_META_Header, sizeof(*header));
    if (header) {
        header->pts        = PSTREAM->pSession->sharingData.tvTimestampNs;
        header->flags      = CORRUPT ? SPA_META_HEADER_FLAG_CORRUPTED : 0;
        header->seq        = PSTREAM->seq++;
        header->dts_offset = 0;
        Debug::log(TRACE, "[pw]  | seq {}", header->seq);
        Debug::log(TRACE, "[pw]  | pts {}", header->pts);
    }

    spa_meta_videotransform* vt = (spa_meta_videotransform*)spa_buffer_find_meta_data(spaBuf, SPA_META_VideoTransform, sizeof(*vt));
    if (vt) {
        vt->transform = pSession->sharingData.transform;
        Debug::log(TRACE, "[pw]  | meta transform {}", vt->transform);
    }

    spa_meta* damage = spa_buffer_find_meta(spaBuf, SPA_META_VideoDamage);
    if (damage) {
        Debug::log(TRACE, "[pw]  | meta has damage");

        spa_region* damageRegion  = (spa_region*)spa_meta_first(damage);
        uint32_t    damageCounter = 0;
        do {
            if (damageCounter >= pSession->sharingData.damageCount) {
                *damageRegion = SPA_REGION(0, 0, 0, 0);
                Debug::log(TRACE, "[pw]  | end damage @ {}: {} {} {} {}", damageCounter, damageRegion->position.x, damageRegion->position.y, damageRegion->size.width,
                           damageRegion->size.height);
                break;
            }

            *damageRegion = SPA_REGION(pSession->sharingData.damage[damageCounter].x, pSession->sharingData.damage[damageCounter].y, pSession->sharingData.damage[damageCounter].w,
                                       pSession->sharingData.damage[damageCounter].h);
            Debug::log(TRACE, "[pw]  | damage @ {}: {} {} {} {}", damageCounter, damageRegion->position.x, damageRegion->position.y, damageRegion->size.width,
                       damageRegion->size.height);
            damageCounter++;
        } while (spa_meta_check(damageRegion + 1, damage) && damageRegion++);

        if (damageCounter < pSession->sharingData.damageCount) {
            // TODO: merge damage properly
            *damageRegion = SPA_REGION(0, 0, pSession->sharingData.frameInfoDMA.w, pSession->sharingData.frameInfoDMA.h);
            Debug::log(TRACE, "[pw]  | damage overflow, damaged whole");
        }
    }

    fillPointer(PSTREAM, spaBuf);

    spa_data* datas = spaBuf->datas;

    Debug::log(TRACE, "[pw]  | size {}x{}", PSTREAM->pSession->sharingData.frameInfoDMA.w, PSTREAM->pSession->sharingData.frameInfoDMA.h);

    for (uint32_t plane = 0; plane < spaBuf->n_datas; plane++) {
        datas[plane].chunk->flags = CORRUPT ? SPA_CHUNK_FLAG_CORRUPTED : SPA_CHUNK_FLAG_NONE;
        datas[plane].chunk->size  = chunkSize(*PSTREAM->currentPWBuffer, plane);

        Debug::log(TRACE, "[pw]  | plane {}", plane);
        Debug::log(TRACE, "[pw]     | fd {}", datas[plane].fd);
        Debug::log(TRACE, "[pw]     | maxsize {}", datas[plane].maxsize);
        Debug::log(TRACE, "[pw]     | size {}", datas[plane].chunk->size);
        Debug::log(TRACE, "[pw]     | stride {}", datas[plane].chunk->stride);
        Debug::log(TRACE, "[pw]     | offset {}", datas[plane].chunk->offset);
        Debug::log(TRACE, "[pw]     | flags {}", datas[plane].chunk->flags);
    }

    Debug::log(TRACE, "[pw] --------------------------------- End enqueue");

    pw_stream_queue_buffer(PSTREAM->stream, PSTREAM->currentPWBuffer->pwBuffer);

    PSTREAM->currentPWBuffer = nullptr;
}

void CPipewireConnection::fillPointer(SPWStream* pStream, spa_buffer* buffer) {
    const auto* META     = spa_buffer_find_meta(buffer, SPA_META_Cursor);
    const auto  PSESSION = pStream->pSession;
    if (!META || !PSESSION->pointer)
        return;

    const auto& POINTER = *PSESSION->pointer;
    auto*       cursor  = (spa_meta_cursor*)META->data;
    *cursor             = {};

    const auto& SELECTION = PSESSION->selection;
    const auto& FRAME     = PSESSION->sharingData.frameInfoDMA;
    int32_t     x = POINTER.m_x, y = POINTER.m_y;
    if (SELECTION.type == TYPE_GEOMETRY && SELECTION.w > 0 && SELECTION.h > 0) {
        x -= (int64_t)SELECTION.x * FRAME.w / SELECTION.w;
        y -= (int64_t)SELECTION.y * FRAME.h / SELECTION.h;
    }

    const auto&   IMAGE = POINTER.m_image;
    const int32_t LEFT = x - POINTER.m_hotspotX, TOP = y - POINTER.m_hotspotY;
    // id 0 means that no pointer is over the source
    if (!POINTER.m_visible || LEFT >= (int32_t)FRAME.w || TOP >= (int32_t)FRAME.h || LEFT + (int32_t)IMAGE.w < 0 || TOP + (int32_t)IMAGE.h < 0)
        return;

    cursor->id       = 1;
    cursor->position = SPA_POINT(x, y);
    cursor->hotspot  = SPA_POINT(POINTER.m_hotspotX, POINTER.m_hotspotY);

    if (IMAGE.pixels.empty() || META->size < sizeof(*cursor) + sizeof(spa_meta_bitmap) + IMAGE.pixels.size())
        return;

    // Readers can skip buffers, so each one carries the image.
    cursor->bitmap_offset = sizeof(*cursor);
    auto* bitmap          = SPA_PTROFF(cursor, cursor->bitmap_offset, spa_meta_bitmap);
    *bitmap               = {.format = SPA_VIDEO_FORMAT_BGRA, .size = SPA_RECTANGLE(IMAGE.w, IMAGE.h), .stride = (int32_t)IMAGE.stride, .offset = sizeof(*bitmap)};
    memcpy(SPA_PTROFF(bitmap, bitmap->offset, uint8_t), IMAGE.pixels.data(), IMAGE.pixels.size());
}

void CPipewireConnection::enqueuePointer(CScreencopyPortal::SSession* pSession) {
    const auto PSTREAM = streamFromSession(pSession);
    if (!PSTREAM || !PSTREAM->streamState || PSTREAM->buffers.empty() || !spa_buffer_find_meta(PSTREAM->buffers.front()->pwBuffer->buffer, SPA_META_Cursor))
        return;

    // The next picture carries the pointer too, so it never waits for a buffer used here.
    pw_time time = {};
    if (pw_stream_get_time_n(PSTREAM->stream, &time, sizeof(time)) < 0 || time.avail_buffers < 2) {
        Debug::log(TRACE, "[pw] no buffer for the pointer alone ({} free, {} queued)", time.avail_buffers, time.queued_buffers);
        return;
    }

    auto* pwBuffer = pw_stream_dequeue_buffer(PSTREAM->stream);
    if (!pwBuffer)
        return;

    spa_buffer* buffer = pwBuffer->buffer;
    fillPointer(PSTREAM, buffer);

    if (auto* header = (spa_meta_header*)spa_buffer_find_meta_data(buffer, SPA_META_Header, sizeof(spa_meta_header))) {
        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        *header = {.pts = SPA_TIMESPEC_TO_NSEC(&now), .seq = PSTREAM->seq++};
    }
    if (auto* damage = (spa_region*)spa_buffer_find_meta_data(buffer, SPA_META_VideoDamage, sizeof(spa_region)))
        *damage = SPA_REGION(0, 0, 0, 0);

    // An empty chunk tells the reader to keep its last picture.
    for (uint32_t plane = 0; plane < buffer->n_datas; plane++) {
        buffer->datas[plane].chunk->size  = 0;
        buffer->datas[plane].chunk->flags = SPA_CHUNK_FLAG_CORRUPTED;
    }

    pw_stream_queue_buffer(PSTREAM->stream, pwBuffer);
}

void CPipewireConnection::dequeue(CScreencopyPortal::SSession* pSession) {
    const auto PSTREAM = streamFromSession(pSession);

    if (!PSTREAM) {
        Debug::log(ERR, "[pw] Attempted dequeue on invalid session??");
        return;
    }

    Debug::log(TRACE, "[pw] dequeue on {}", (void*)PSTREAM);

    const auto PWBUF = pw_stream_dequeue_buffer(PSTREAM->stream);

    if (!PWBUF) {
        Debug::log(TRACE, "[pw] dequeue failed");
        PSTREAM->currentPWBuffer = nullptr;
        return;
    }

    const auto PBUF = (SBuffer*)PWBUF->user_data;

    PSTREAM->currentPWBuffer = PBUF;
}

std::unique_ptr<SBuffer> CPipewireConnection::createBuffer(CPipewireConnection::SPWStream* pStream, bool dmabuf) {
    std::unique_ptr<SBuffer> pBuffer = std::make_unique<SBuffer>();

    pBuffer->isDMABUF = dmabuf;

    Debug::log(TRACE, "[pw] createBuffer: type {}", dmabuf ? "dma" : "shm");

    if (dmabuf) {
        pBuffer->w   = pStream->pSession->sharingData.frameInfoDMA.w;
        pBuffer->h   = pStream->pSession->sharingData.frameInfoDMA.h;
        pBuffer->fmt = pStream->pSession->sharingData.frameInfoDMA.fmt;

        uint32_t flags = GBM_BO_USE_RENDERING;

        if (pStream->pwVideoInfo.modifier != DRM_FORMAT_MOD_INVALID) {
            uint64_t* mods = (uint64_t*)&pStream->pwVideoInfo.modifier;
            pBuffer->bo    = gbm_bo_create_with_modifiers2(g_pPortalManager->m_sWaylandConnection.gbmDevice, pBuffer->w, pBuffer->h, pBuffer->fmt, mods, 1, flags);
        } else {
            pBuffer->bo = gbm_bo_create(g_pPortalManager->m_sWaylandConnection.gbmDevice, pBuffer->w, pBuffer->h, pBuffer->fmt, flags);
        }

        if (!pBuffer->bo) {
            Debug::log(ERR, "[pw] Couldn't create a drm buffer");
            return nullptr;
        }

        pBuffer->planeCount = gbm_bo_get_plane_count(pBuffer->bo);

        auto params = makeShared<CCZwpLinuxBufferParamsV1>(g_pPortalManager->m_sWaylandConnection.linuxDmabuf->sendCreateParams());
        if (!params) {
            Debug::log(ERR, "[pw] zwp_linux_dmabuf_v1_create_params failed");
            gbm_bo_destroy(pBuffer->bo);
            return nullptr;
        }

        for (size_t plane = 0; plane < (size_t)pBuffer->planeCount; plane++) {
            pBuffer->size[plane]   = 0;
            pBuffer->stride[plane] = gbm_bo_get_stride_for_plane(pBuffer->bo, plane);
            pBuffer->offset[plane] = gbm_bo_get_offset(pBuffer->bo, plane);
            uint64_t mod           = gbm_bo_get_modifier(pBuffer->bo);
            pBuffer->fd[plane]     = gbm_bo_get_fd_for_plane(pBuffer->bo, plane);

            if (pBuffer->fd[plane] < 0) {
                Debug::log(ERR, "[pw] gbm_bo_get_fd_for_plane failed");
                params.reset();
                gbm_bo_destroy(pBuffer->bo);
                for (size_t plane_tmp = 0; plane_tmp < plane; plane_tmp++) {
                    close(pBuffer->fd[plane_tmp]);
                }
                return NULL;
            }

            params->sendAdd(pBuffer->fd[plane], plane, pBuffer->offset[plane], pBuffer->stride[plane], mod >> 32, mod & 0xffffffff);
        }

        pBuffer->wlBuffer = makeShared<CCWlBuffer>(params->sendCreateImmed(pBuffer->w, pBuffer->h, pBuffer->fmt, /* flags */ (zwpLinuxBufferParamsV1Flags)0));
        params.reset();

        if (!pBuffer->wlBuffer) {
            Debug::log(ERR, "[pw] zwp_linux_buffer_params_v1_create_immed failed");
            gbm_bo_destroy(pBuffer->bo);
            for (size_t plane = 0; plane < (size_t)pBuffer->planeCount; plane++) {
                close(pBuffer->fd[plane]);
            }

            return nullptr;
        }
    } else {

        pBuffer->w   = pStream->pSession->sharingData.frameInfoSHM.w;
        pBuffer->h   = pStream->pSession->sharingData.frameInfoSHM.h;
        pBuffer->fmt = pStream->pSession->sharingData.frameInfoSHM.fmt;

        pBuffer->planeCount = 1;
        pBuffer->size[0]    = pStream->pSession->sharingData.frameInfoSHM.size;
        pBuffer->stride[0]  = pStream->pSession->sharingData.frameInfoSHM.stride;
        pBuffer->offset[0]  = 0;
        pBuffer->fd[0]      = anonymous_shm_open();

        if (pBuffer->fd[0] == -1) {
            Debug::log(ERR, "[screencopy] anonymous_shm_open failed");
            return nullptr;
        }

        if (ftruncate(pBuffer->fd[0], pBuffer->size[0]) < 0) {
            Debug::log(ERR, "[screencopy] ftruncate failed");
            return nullptr;
        }

        pBuffer->wlBuffer = import_wl_shm_buffer(pBuffer->fd[0], wlSHMFromDrmFourcc(pStream->pSession->sharingData.frameInfoSHM.fmt), pStream->pSession->sharingData.frameInfoSHM.w,
                                                 pStream->pSession->sharingData.frameInfoSHM.h, pStream->pSession->sharingData.frameInfoSHM.stride);
        if (!pBuffer->wlBuffer) {
            Debug::log(ERR, "[screencopy] import_wl_shm_buffer failed");
            return nullptr;
        }
    }

    return pBuffer;
}

void CPipewireConnection::updateStreamParam(SPWStream* pStream) {
    Debug::log(TRACE, "[pw] update stream params");

    uint8_t                 paramsBuf[2][1024];
    spa_pod_dynamic_builder dynBuilder[2];
    spa_pod_dynamic_builder_init(&dynBuilder[0], paramsBuf[0], sizeof(paramsBuf[0]), 2048);
    spa_pod_dynamic_builder_init(&dynBuilder[1], paramsBuf[1], sizeof(paramsBuf[1]), 2048);
    const spa_pod*   params[2];

    spa_pod_builder* builder[2] = {&dynBuilder[0].b, &dynBuilder[1].b};
    uint32_t         n_params   = buildFormatsFor(builder, params, pStream);

    pw_stream_update_params(pStream->stream, params, n_params);
    spa_pod_dynamic_builder_clean(&dynBuilder[0]);
    spa_pod_dynamic_builder_clean(&dynBuilder[1]);
}
