#include "PointerCapture.hpp"
#include "../core/PortalManager.hpp"
#include "../helpers/Log.hpp"
#include "ScreencopyShared.hpp"
#include <sys/mman.h>
#include <unistd.h>

static constexpr uint32_t MAX_SIDE = 1024;

bool                      CPointerCapture::supported() {
    const auto& WL = g_pPortalManager->m_sWaylandConnection;
    return WL.imageCopy && WL.outputSource && WL.enzuiSeat && WL.shm;
}

SP<CCEnzuiRecorderSessionV1> CPointerCapture::recorderSession(const std::string& handle) {
    const auto& WL = g_pPortalManager->m_sWaylandConnection;
    if (!WL.recorderConsent || !supported())
        return nullptr;

    bool known   = false;
    auto session = makeShared<CCEnzuiRecorderSessionV1>(WL.recorderConsent->sendGetSession(handle.c_str()));
    session->setKnown([&known](CCEnzuiRecorderSessionV1*, uint32_t answer) { known = answer == 1; });
    const bool ANSWERED = wl_display_roundtrip(WL.display) >= 0;
    session->setKnown([](CCEnzuiRecorderSessionV1*, uint32_t) {});
    return ANSWERED && known ? session : nullptr;
}

void CPointerCapture::shareInput(SP<CCEnzuiRecorderSessionV1> recorder, int32_t x, int32_t y, int32_t w, int32_t h) {
    m_input = {.recorder = recorder, .x = x, .y = y, .w = w, .h = h};
    startInput();
}

void CPointerCapture::startInput() {
    if (m_input.recorder && m_source)
        m_input.recorder->sendShare(m_source->resource(), m_input.x, m_input.y, m_input.w, m_input.h);
}

CPointerCapture::CPointerCapture(SP<CCWlOutput> output, std::function<void()> onChange) : m_onChange(onChange) {
    follow(makeShared<CCExtImageCaptureSourceV1>(g_pPortalManager->m_sWaylandConnection.outputSource->sendCreateSource(output->resource())));
}

CPointerCapture::CPointerCapture(uint64_t windowAddress, std::function<void()> onChange) : m_onChange(onChange) {
    findWindow(windowAddress);
}

CPointerCapture::~CPointerCapture() {
    stopImage();
    dropBuffer();
}

void CPointerCapture::findWindow(uint64_t address) {
    const auto& WL      = g_pPortalManager->m_sWaylandConnection;
    const auto& MAPPING = g_pPortalManager->m_sHelpers.toplevelMapping;
    if (!WL.toplevelSource || !WL.toplevelListGlobal || !MAPPING || !address)
        return;

    m_toplevels = makeShared<CCExtForeignToplevelListV1>(
        (wl_proxy*)wl_registry_bind((wl_registry*)WL.registry->resource(), WL.toplevelListGlobal, &ext_foreign_toplevel_list_v1_interface, 1));
    m_toplevels->setToplevel([this, address](CCExtForeignToplevelListV1* r, wl_proxy* proxy) {
        const auto HANDLE = m_handles.emplace_back(makeShared<CCExtForeignToplevelHandleV1>(proxy));
        const auto WINDOW = m_mappings.emplace_back(g_pPortalManager->m_sHelpers.toplevelMapping->requestWindow(HANDLE->resource()));
        WINDOW->setWindowAddress([this, address, HANDLE](CCHyprlandToplevelWindowMappingHandleV1* r, uint32_t hi, uint32_t lo) {
            if (m_cursor || (((uint64_t)hi << 32) | lo) != address)
                return;
            follow(makeShared<CCExtImageCaptureSourceV1>(g_pPortalManager->m_sWaylandConnection.toplevelSource->sendCreateSource(HANDLE->resource())));
        });
    });
}

void CPointerCapture::follow(SP<CCExtImageCaptureSourceV1> source) {
    const auto& WL = g_pPortalManager->m_sWaylandConnection;

    m_source = source;
    startInput();

    m_pointer = makeShared<CCWlPointer>((wl_proxy*)wl_seat_get_pointer(WL.enzuiSeat));
    m_cursor  = makeShared<CCExtImageCopyCaptureCursorSessionV1>(WL.imageCopy->sendCreatePointerCursorSession(source->resource(), m_pointer->resource()));

    m_cursor->setEnter([this](CCExtImageCopyCaptureCursorSessionV1* r) {
        m_visible = true;
        startImage();
    });
    m_cursor->setLeave([this](CCExtImageCopyCaptureCursorSessionV1* r) {
        m_visible = false;
        stopImage();
        m_onChange();
    });
    m_cursor->setPosition([this](CCExtImageCopyCaptureCursorSessionV1* r, int32_t x, int32_t y) {
        m_x = x;
        m_y = y;
        if (!m_session)
            startImage();
        m_onChange();
    });
    m_cursor->setHotspot([this](CCExtImageCopyCaptureCursorSessionV1* r, int32_t x, int32_t y) {
        m_hotspotX = x;
        m_hotspotY = y;
        m_onChange();
    });
}

void CPointerCapture::startImage() {
    // The compositor sends an empty image while the pointer is elsewhere, so each visit gets its own session.
    stopImage();
    m_shm.w = m_shm.h = 0;
    m_shm.hasFormat   = false;

    m_session = makeShared<CCExtImageCopyCaptureSessionV1>(m_cursor->sendGetCaptureSession());
    m_session->setBufferSize([this](CCExtImageCopyCaptureSessionV1* r, uint32_t w, uint32_t h) {
        m_shm.w = w;
        m_shm.h = h;
    });
    m_session->setShmFormat([this](CCExtImageCopyCaptureSessionV1* r, uint32_t format) {
        if (pwFromDrmFourcc(drmFourccFromSHM((wl_shm_format)format)) != SPA_VIDEO_FORMAT_BGRA)
            return;
        m_shm.hasFormat = true;
        m_shm.format    = (wl_shm_format)format;
    });
    m_session->setDone([this](CCExtImageCopyCaptureSessionV1* r) {
        if (!m_frame)
            captureImage();
    });
    m_session->setStopped([this](CCExtImageCopyCaptureSessionV1* r) { stopImage(); });
}

void CPointerCapture::stopImage() {
    m_frame.reset();
    m_session.reset();
}

void CPointerCapture::dropBuffer() {
    m_shm.buffer.reset();
    if (m_shm.data)
        munmap(m_shm.data, m_shm.size);
    m_shm.data = nullptr;
}

void CPointerCapture::captureImage() {
    if (!m_session || !m_shm.hasFormat || !m_shm.w || !m_shm.h || m_shm.w > MAX_SIDE || m_shm.h > MAX_SIDE)
        return;

    if (!m_shm.buffer || m_shm.bufferW != m_shm.w || m_shm.bufferH != m_shm.h) {
        dropBuffer();

        const uint32_t STRIDE = m_shm.w * 4;
        const int      FD     = anonymous_shm_open();
        m_shm.size            = (size_t)STRIDE * m_shm.h;
        if (FD < 0)
            return;
        if (ftruncate(FD, m_shm.size) == 0) {
            void* data = mmap(nullptr, m_shm.size, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
            if (data != MAP_FAILED) {
                m_shm.data   = data;
                m_shm.buffer = import_wl_shm_buffer(FD, m_shm.format, m_shm.w, m_shm.h, STRIDE);
            }
        }
        close(FD);
        if (!m_shm.buffer)
            return;
        m_shm.bufferW = m_shm.w;
        m_shm.bufferH = m_shm.h;
    }

    m_frame = makeShared<CCExtImageCopyCaptureFrameV1>(m_session->sendCreateFrame());
    m_frame->setReady([this](CCExtImageCopyCaptureFrameV1* r) { onImageReady(); });
    m_frame->setFailed([this](CCExtImageCopyCaptureFrameV1* r, extImageCopyCaptureFrameV1FailureReason reason) { onImageFailed(reason); });
    m_frame->sendAttachBuffer(m_shm.buffer->resource());
    m_frame->sendDamageBuffer(0, 0, m_shm.bufferW, m_shm.bufferH);
    m_frame->sendCapture();
}

void CPointerCapture::onImageReady() {
    const auto* PIXELS = (const uint8_t*)m_shm.data;
    m_image            = {.w = m_shm.bufferW, .h = m_shm.bufferH, .stride = m_shm.bufferW * 4, .pixels = {PIXELS, PIXELS + m_shm.size}};
    // A session allows one frame at a time.
    m_frame.reset();
    m_onChange();
    // Answered when the image changes.
    captureImage();
}

void CPointerCapture::onImageFailed(uint32_t reason) {
    m_frame.reset();
    if (reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED)
        captureImage();
}
