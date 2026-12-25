#pragma once

#include "wayland.hpp"
#include "hyprland-toplevel-mapping-v1.hpp"
#include "wlr-foreign-toplevel-management-unstable-v1.hpp"
#include <memory>
#include <vector>
#include "../includes.hpp"

class CToplevelMappingManager {
  public:
    CToplevelMappingManager(SP<CCHyprlandToplevelMappingManagerV1> mgr);

    uint64_t getWindowForToplevel(SP<CCZwlrForeignToplevelHandleV1> handle);
    // Asks for the window behind an ext_foreign_toplevel_handle_v1.
    SP<CCHyprlandToplevelWindowMappingHandleV1> requestWindow(wl_proxy* toplevel);

  private:
    SP<CCHyprlandToplevelMappingManagerV1>                          m_pManager = nullptr;

    std::unordered_map<SP<CCZwlrForeignToplevelHandleV1>, uint64_t> m_muAddresses;
    std::vector<SP<CCHyprlandToplevelWindowMappingHandleV1>>        m_vHandles;
    void                                                            fetchWindowForToplevel(SP<CCZwlrForeignToplevelHandleV1> handle);

    friend struct SToplevelHandle;
    friend class CToplevelManager;
};