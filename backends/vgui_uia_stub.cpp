#include <vgui/backend/vgui_uia.h>

extern "C" int vgui_uia_attach(void*, vgui_context*)
{
	return 0;
}

extern "C" void vgui_uia_refresh(void*)
{
}

extern "C" void vgui_uia_detach(void*)
{
}
