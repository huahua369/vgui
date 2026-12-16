#pragma once

#include <vgui/vgui.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Attach the Windows UI Automation provider to a native HWND and vgui tree.
 * `native_window` is an HWND passed as an opaque pointer. Attach and detach
 * belong on the window's UI thread; refresh may be called from another thread.
 * The context and window must remain alive until detach. Returns 1 when
 * attached, 0 on failure or on platforms without a UIA provider. */
VGUI_API int vgui_uia_attach(void* native_window, vgui_context* context);
VGUI_API void vgui_uia_refresh(void* native_window);
VGUI_API void vgui_uia_detach(void* native_window);

#ifdef __cplusplus
}
#endif
