#pragma once

#include "wayland.hpp"
#include "hyprland-toplevel-mapping-v1.hpp"
#include "ext-foreign-toplevel-list-v1.hpp"
#include "ext-image-capture-source-v1.hpp"
#include "ext-image-copy-capture-v1.hpp"
#include "enzui-recorder-consent-v1.hpp"
#include "wlr-foreign-toplevel-management-unstable-v1.hpp"
#include <cstdint>
#include <functional>
#include <vector>
#include "../includes.hpp"

// Follows the pointer over a shared source, for streams that carry it beside the picture.
class CPointerCapture {
  public:
    // onChange runs after the pointer moved, left the source or changed its image.
    CPointerCapture(SP<CCWlOutput> output, std::function<void()> onChange);
    CPointerCapture(uint64_t windowAddress, std::function<void()> onChange);
    ~CPointerCapture();

    static bool supported();

    // The verified screen recorder's session, which may also get presses and scrolls, or null.
    static SP<CCEnzuiRecorderSessionV1> recorderSession(const std::string& handle);
    // Lets the compositor send them to the recorder while this object lives. The portal never sees them.
    void shareInput(SP<CCEnzuiRecorderSessionV1> recorder, int32_t x, int32_t y, int32_t w, int32_t h);

    struct SImage {
        uint32_t             w = 0, h = 0, stride = 0;
        std::vector<uint8_t> pixels;
    };

    // In pixels of the shared source.
    bool    m_visible = false;
    int32_t m_x = 0, m_y = 0;
    int32_t m_hotspotX = 0, m_hotspotY = 0;
    SImage  m_image;

  private:
    void                                                     follow(SP<CCExtImageCaptureSourceV1> source);
    void                                                     findWindow(uint64_t address);
    void                                                     startImage();
    void                                                     stopImage();
    void                                                     captureImage();
    void                                                     onImageReady();
    void                                                     onImageFailed(uint32_t reason);

    std::function<void()>                                    m_onChange;
    void                                                     startInput();

    struct {
        SP<CCEnzuiRecorderSessionV1> recorder;
        int32_t                      x = 0, y = 0, w = 0, h = 0;
    } m_input;
    SP<CCExtImageCaptureSourceV1>                            m_source;
    SP<CCWlPointer>                                          m_pointer;
    SP<CCExtImageCopyCaptureCursorSessionV1>                 m_cursor;
    SP<CCExtImageCopyCaptureSessionV1>                       m_session;
    SP<CCExtImageCopyCaptureFrameV1>                         m_frame;

    SP<CCExtForeignToplevelListV1>                           m_toplevels;
    std::vector<SP<CCExtForeignToplevelHandleV1>>            m_handles;
    std::vector<SP<CCHyprlandToplevelWindowMappingHandleV1>> m_mappings;

    struct {
        uint32_t       w = 0, h = 0;
        bool           hasFormat = false;
        wl_shm_format  format    = WL_SHM_FORMAT_ARGB8888;
        SP<CCWlBuffer> buffer;
        void*          data    = nullptr;
        size_t         size    = 0;
        uint32_t       bufferW = 0, bufferH = 0;
    } m_shm;

    void dropBuffer();
};
