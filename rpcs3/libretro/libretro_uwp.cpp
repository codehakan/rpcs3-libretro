// Xbox (UWP) build of the core. The port's native Vulkan swapchain (vkutils/swapchain_uwp.hpp)
// hands frames to its app shell through these two functions. The core never takes that path:
// a libretro frontend that gives no hardware context gets every frame through memory
// (g_libretro_software_present, the headless swapchain), so they only have to exist.
#include "stdafx.h"

void uwp_get_display_size(u32& width, u32& height)
{
	width = 1280;
	height = 720;
}

void uwp_present_frame(const void* /*bgra_pixels*/, u32 /*width*/, u32 /*height*/)
{
}

extern "C"
{
	// MSVC intrinsic the SPU code calls (SPUThread.cpp); MinGW has no out-of-line copy.
	// Same as the Xbox port's uwp/app/uwp_stubs.cpp, which the core does not link whole.
	void __movsb(unsigned char* dst, const unsigned char* src, size_t n)
	{
		__asm__ __volatile__("rep movsb" : "+D"(dst), "+S"(src), "+c"(n) : : "memory");
	}
}
