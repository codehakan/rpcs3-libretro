find_package(PkgConfig)
include(ExternalProject)
include(CMakeDependentOption)

set(CMAKE_CXX_STANDARD 20)

# Defines the ARCHITECTURE variable
include("DetectArchitecture.cmake")

# Warnings are silenced for 3rdparty code
if(NOT MSVC)
	add_compile_options("$<$<COMPILE_LANGUAGE:CXX,C>:-w>")
endif()

# Dummy target to use when lib isn't available
add_library(3rdparty_dummy_lib INTERFACE)


# ZLib
add_subdirectory(zlib EXCLUDE_FROM_ALL)

# ZSTD
add_subdirectory(zstd EXCLUDE_FROM_ALL)

# Protobuf
add_subdirectory(protobuf EXCLUDE_FROM_ALL)

# libPNG
add_subdirectory(libpng EXCLUDE_FROM_ALL)


# pugixml
if (USE_SYSTEM_PUGIXML)
	pkg_check_modules(PUGIXML REQUIRED IMPORTED_TARGET pugixml>=1.15)
	add_library(pugixml INTERFACE)
	target_link_libraries(pugixml INTERFACE PkgConfig::PUGIXML)
else()
	add_subdirectory(pugixml EXCLUDE_FROM_ALL)
endif()

if (USE_SYSTEM_VULKAN_MEMORY_ALLOCATOR)
	find_package(VulkanMemoryAllocator REQUIRED GLOBAL)
	add_library(3rdparty::vulkanmemoryallocator ALIAS GPUOpen::VulkanMemoryAllocator)
else()
	add_library(3rdparty_vulkanmemoryallocator INTERFACE)
	target_include_directories(3rdparty_vulkanmemoryallocator SYSTEM INTERFACE GPUOpen/VulkanMemoryAllocator/include)
	add_library(3rdparty::vulkanmemoryallocator ALIAS 3rdparty_vulkanmemoryallocator)
endif()

# libusb
if(CMAKE_SYSTEM_NAME MATCHES "DragonFly|FreeBSD")
	pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0>=1.0 )
	cmake_dependent_option(USE_SYSTEM_LIBUSB "Use system libusb-1.0 as shared library" ON
			"LIBUSB_FOUND" OFF)
else()
	pkg_check_modules(LIBUSB IMPORTED_TARGET libusb-1.0>=1.0 )
	cmake_dependent_option(USE_SYSTEM_LIBUSB "Use system libusb-1.0 as shared library" OFF
			"LIBUSB_FOUND" OFF)
endif()
if(CMAKE_SYSTEM_NAME MATCHES "DragonFly|FreeBSD")
	# Always use system libusb as reference implementation isn't supported
	add_library(usb-1.0-shared INTERFACE)
	target_link_libraries(usb-1.0-shared INTERFACE PkgConfig::LIBUSB)
elseif(MSVC)
	# Windows time.h defines timespec but doesn't add any flag for it, which makes libusb attempt to define it again
	add_definitions(-DHAVE_STRUCT_TIMESPEC=1)
	add_subdirectory(libusb EXCLUDE_FROM_ALL)
else()
	if(USE_SYSTEM_LIBUSB)
		# we have the system libusb and have selected to use it
		add_library(usb-1.0-shared INTERFACE)
		target_link_libraries(usb-1.0-shared INTERFACE PkgConfig::LIBUSB)
	else()
		# we don't have the system libusb, so we compile from submodule
		unset(LIBUSB_LIBRARIES CACHE)
		add_subdirectory(libusb EXCLUDE_FROM_ALL)

		if (NOT TARGET usb-1.0 AND TARGET usb-1.0-static)
			add_library(usb-1.0 ALIAS usb-1.0-static)
		endif()
	endif()
endif()


# glslang
add_subdirectory(glslang EXCLUDE_FROM_ALL)

# yaml-cpp
add_subdirectory(yaml-cpp)


# OpenGL

# GLU is not linked: there is not a single glu* call in the tree, and on a
# libretro core it is one more NEEDED entry a frontend's sandbox has to provide.
# That one is real - the RetroArch flatpak's runtime does not carry libGLU, so a
# core that names it does not load there at all.
if (NOT ANDROID AND NOT APPLE AND NOT RPCS3_UWP)
	find_package(OpenGL REQUIRED OPTIONAL_COMPONENTS EGL OpenGL)

	add_library(3rdparty_opengl INTERFACE)
	target_include_directories(3rdparty_opengl SYSTEM INTERFACE GL)

	if (WIN32)
		if(NOT MSVC)
			target_link_libraries(3rdparty_opengl INTERFACE OpenGL::GL OpenGL::GLU)
		else()
			target_link_libraries(3rdparty_opengl INTERFACE dxgi.lib d2d1.lib dwrite.lib)
		endif()
	elseif(TARGET OpenGL::OpenGL)
		# The core: libOpenGL alone, so that it loads without X11. GLX is found
		# at run time (rpcs3/libretro/libretro_x11_runtime.cpp).
		target_link_libraries(3rdparty_opengl INTERFACE OpenGL::OpenGL)
	else()
		target_link_libraries(3rdparty_opengl INTERFACE OpenGL::GL OpenGL::GLX)
	endif()
else()
	add_library(3rdparty_opengl INTERFACE)
	target_compile_definitions(3rdparty_opengl INTERFACE WITHOUT_OPENGL=1)
endif()

# stblib
add_subdirectory(stblib)

# SoundTouch
add_subdirectory(SoundTouch EXCLUDE_FROM_ALL)

# Vulkan
set(VULKAN_TARGET 3rdparty_dummy_lib)
if(USE_VULKAN)
	if(APPLE)
		if(USE_SYSTEM_MVK)
			message(STATUS "RPCS3: Using system MoltenVK")
		else()
			message(STATUS "RPCS3: MoltenVK submodule")

			execute_process(COMMAND "${CMAKE_COMMAND}" -G "${CMAKE_GENERATOR}" .
				WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/MoltenVK"
			)
			execute_process(COMMAND "${CMAKE_COMMAND}" --build .
				WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/MoltenVK"
			)

			add_library(moltenvk_lib SHARED IMPORTED)
			add_dependencies(moltenvk_lib moltenvk)
			set_target_properties(moltenvk_lib
				PROPERTIES IMPORTED_LOCATION "{Vulkan_LIBRARY}"
			)

			set(VULKAN_SDK "${CMAKE_CURRENT_SOURCE_DIR}/MoltenVK/MoltenVK/MoltenVK")
			set(VK_ICD_FILENAMES "${CMAKE_CURRENT_SOURCE_DIR}/MoltenVK/MoltenVK/MoltenVK/icd/MoltenVK_icd.json")
			set(Vulkan_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/MoltenVK/MoltenVK/MoltenVK/include")
			set(Vulkan_LIBRARY "${CMAKE_CURRENT_SOURCE_DIR}/MoltenVK/MoltenVK/Build/Products/Release/dynamic/libMoltenVK.dylib")
			set(Vulkan_TOOLS "${CMAKE_CURRENT_SOURCE_DIR}/MoltenVK/MoltenVK/Build/Products/Release")
		endif()
	endif()

	if(RPCS3_UWP)
		# No Vulkan loader on UWP: a small shim loads Mesa's Dozen (Vulkan on D3D12) from the
		# package. Headers come from Khronos Vulkan-Headers (RPCS3_UWP_VULKAN_INCLUDE_DIR).
		set(UWP_VKSHIM_THUNKS ${CMAKE_BINARY_DIR}/uwp_vkshim/vkshim_thunks.c)
		add_custom_command(
			OUTPUT ${UWP_VKSHIM_THUNKS}
			COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/uwp_vkshim
			COMMAND python3 ${CMAKE_SOURCE_DIR}/uwp/vkshim/gen_vkshim.py ${UWP_VKSHIM_THUNKS}
				${RPCS3_UWP_VULKAN_INCLUDE_DIR}/vulkan/vulkan_core.h ${RPCS3_UWP_VULKAN_INCLUDE_DIR}/vulkan/vulkan_win32.h
			DEPENDS ${CMAKE_SOURCE_DIR}/uwp/vkshim/gen_vkshim.py)
		add_library(uwp_vkshim STATIC ${CMAKE_SOURCE_DIR}/uwp/vkshim/vkshim.cpp ${UWP_VKSHIM_THUNKS})
		target_include_directories(uwp_vkshim SYSTEM PUBLIC ${RPCS3_UWP_VULKAN_INCLUDE_DIR})
		target_compile_definitions(uwp_vkshim PRIVATE VK_USE_PLATFORM_WIN32_KHR)

		add_library(3rdparty_vulkan INTERFACE)
		target_compile_definitions(3rdparty_vulkan INTERFACE -DHAVE_VULKAN)
		target_link_libraries(3rdparty_vulkan INTERFACE uwp_vkshim)
		set(VULKAN_TARGET 3rdparty_vulkan)
	else()
	find_package(Vulkan)
	endif()
	if(RPCS3_UWP)
	elseif(VULKAN_FOUND)
		add_library(3rdparty_vulkan INTERFACE)
		target_compile_definitions(3rdparty_vulkan INTERFACE -DHAVE_VULKAN)
		target_link_libraries(3rdparty_vulkan INTERFACE Vulkan::Vulkan)

		if(UNIX AND NOT APPLE AND NOT ANDROID)
			find_package(Wayland)
			if (WAYLAND_FOUND)
				target_include_directories(3rdparty_vulkan
					SYSTEM INTERFACE ${WAYLAND_INCLUDE_DIR})
			endif()
		endif()

		set(VULKAN_TARGET 3rdparty_vulkan)
	else()
		message(WARNING "USE_VULKAN was enabled, but libvulkan was not found. RPCS3 will be compiled without Vulkan support.")
		if(APPLE)
			message(FATAL_ERROR "To build without Vulkan support on macOS, please disable USE_VULKAN.")
		endif()
	endif()
endif()

# AsmJit
add_subdirectory(asmjit EXCLUDE_FROM_ALL)

# FFMPEG
# The alias further down is created unconditionally, so skipping this block
# outright leaves "3rdparty::ffmpeg" pointing at a target that was never made
# and configuration fails - Android has never been configured through here.
# A system ffmpeg is something the caller has had to provide deliberately, so
# when there is one, let Android take the same path as everyone else.
if((NOT ANDROID OR USE_SYSTEM_FFMPEG) AND NOT RPCS3_UWP)
	add_library(3rdparty_ffmpeg INTERFACE)

	# Select the version of ffmpeg to use, default is builtin
	if(USE_SYSTEM_FFMPEG)
		message(STATUS "RPCS3: using shared ffmpeg")
		find_package(FFMPEG REQUIRED)

		target_include_directories(3rdparty_ffmpeg SYSTEM INTERFACE ${FFMPEG_INCLUDE_DIR})
		target_link_libraries(3rdparty_ffmpeg INTERFACE ${FFMPEG_LIBRARIES})
	else()
		message(STATUS "RPCS3: using builtin ffmpeg")
		add_subdirectory(ffmpeg EXCLUDE_FROM_ALL)

		# The submodule target also carries the platform system libraries
		# (e.g. the frameworks on macOS).
		target_link_libraries(3rdparty_ffmpeg INTERFACE ffmpeg)
		target_include_directories(3rdparty_ffmpeg SYSTEM INTERFACE "ffmpeg/include")
	endif()
elseif(RPCS3_UWP)
	# The prebuilt ffmpeg-core download is MSVC/desktop only. Use its headers and link
	# libraries built for UWP from RPCS3_UWP_FFMPEG_LIB_DIR when provided.
	add_library(3rdparty_ffmpeg INTERFACE)
	target_include_directories(3rdparty_ffmpeg SYSTEM INTERFACE "ffmpeg/include")
	if(RPCS3_UWP_FFMPEG_LIB_DIR)
		target_link_libraries(3rdparty_ffmpeg INTERFACE
			${RPCS3_UWP_FFMPEG_LIB_DIR}/libavformat.a
			${RPCS3_UWP_FFMPEG_LIB_DIR}/libavcodec.a
			${RPCS3_UWP_FFMPEG_LIB_DIR}/libswscale.a
			${RPCS3_UWP_FFMPEG_LIB_DIR}/libswresample.a
			${RPCS3_UWP_FFMPEG_LIB_DIR}/libavutil.a
			bcrypt)
	endif()
endif()


# GLEW
add_library(3rdparty_glew INTERFACE)
if(NOT WIN32 AND NOT ANDROID AND NOT APPLE)
	# A libretro core is dropped into a frontend on a machine nobody here
	# chose, so it must not go out needing libGLEW.so.2.2 by soname -
	# distributions disagree about that one, and the core then fails to load
	# with nothing but a dynamic linker error to go on. Setting
	# GLEW_USE_STATIC_LIBS is not enough on its own: FindGLEW honours it only
	# in some versions and quietly hands back the shared target in the rest,
	# which is what happened to the first build that went out. So look the
	# archive up directly and say in the configure log which one was taken.
	set(GLEW_USE_STATIC_LIBS ON)
	find_package(GLEW REQUIRED)
	find_library(GLEW_STATIC_ARCHIVE NAMES libGLEW.a libglew.a)
	if(GLEW_STATIC_ARCHIVE)
		message(STATUS "GLEW: linking statically against ${GLEW_STATIC_ARCHIVE}")
		target_link_libraries(3rdparty_glew INTERFACE ${GLEW_STATIC_ARCHIVE})
		# The archive is a bare path, so its headers do not come along with it.
		target_include_directories(3rdparty_glew INTERFACE ${GLEW_INCLUDE_DIRS})
		target_compile_definitions(3rdparty_glew INTERFACE GLEW_STATIC)
	else()
		message(STATUS "GLEW: no static archive found, linking the shared library")
		target_link_libraries(3rdparty_glew INTERFACE GLEW::GLEW)
	endif()
endif()


# LLVM
add_subdirectory(llvm EXCLUDE_FROM_ALL)

# WOLFSSL
add_subdirectory(wolfssl EXCLUDE_FROM_ALL)

# CURL
add_subdirectory(curl EXCLUDE_FROM_ALL)

# MINIUPNP
add_subdirectory(miniupnp EXCLUDE_FROM_ALL)

# RTMIDI
add_subdirectory(rtmidi EXCLUDE_FROM_ALL)

# FUSION
add_subdirectory(fusion EXCLUDE_FROM_ALL)

# add nice ALIAS targets for ease of use
if(USE_SYSTEM_LIBUSB)
	add_library(3rdparty::libusb ALIAS usb-1.0-shared)
else()
	add_library(3rdparty::libusb ALIAS usb-1.0-static)
endif()
add_library(3rdparty::zlib ALIAS 3rdparty_zlib)
add_library(3rdparty::zstd ALIAS 3rdparty_zstd)
add_library(3rdparty::protobuf ALIAS 3rdparty_protobuf)
add_library(3rdparty::pugixml ALIAS pugixml)
add_library(3rdparty::glslang ALIAS 3rdparty_glslang)
add_library(3rdparty::yaml-cpp ALIAS yaml-cpp)
add_library(3rdparty::libpng ALIAS ${LIBPNG_TARGET})
add_library(3rdparty::opengl ALIAS 3rdparty_opengl)
add_library(3rdparty::stblib ALIAS 3rdparty_stblib)
add_library(3rdparty::vulkan ALIAS ${VULKAN_TARGET})
add_library(3rdparty::ffmpeg ALIAS 3rdparty_ffmpeg)
add_library(3rdparty::glew ALIAS 3rdparty_glew)
add_library(3rdparty::wolfssl ALIAS wolfssl)
add_library(3rdparty::libcurl ALIAS 3rdparty_libcurl)
add_library(3rdparty::soundtouch ALIAS soundtouch)
add_library(3rdparty::miniupnpc ALIAS 3rdparty_miniupnpc)
add_library(3rdparty::rtmidi ALIAS rtmidi)
add_library(3rdparty::fusion ALIAS Fusion)

# hidapi: the core's pads come from the libretro frontend, so 3rdparty/hidapi is not
# carried (.upstream-excluded); upstream's rpcs3_emu still names the target (Wiimote to GunCon3).
if(NOT TARGET 3rdparty::hidapi)
	add_library(3rdparty_hidapi_none INTERFACE)
	add_library(3rdparty::hidapi ALIAS 3rdparty_hidapi_none)
endif()
