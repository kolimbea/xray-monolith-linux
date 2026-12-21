# Source list mirrors xrCore.vcxproj (Release|x64), minus Windows-only files.
file(GLOB XRCORE_SRC CONFIGURE_DEPENDS *.cpp)
list(REMOVE_ITEM XRCORE_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/xrDebug.cpp                  # excluded on Windows too
    ${CMAKE_CURRENT_SOURCE_DIR}/xrDebugNew.cpp               # replaced by Common/linux/xrDebug_linux.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/LocatorAPI_Notifications.cpp # excluded on Windows; unused
    ${CMAKE_CURRENT_SOURCE_DIR}/FileSystem_borland.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/xrMemory_subst_borland.cpp)

# Make sure the glob did not pick up anything the Visual Studio project does not build.
file(READ xrCore.vcxproj _vcx)
foreach(f ${XRCORE_SRC})
    get_filename_component(n ${f} NAME)
    string(FIND "${_vcx}" "Include=\"${n}\"" _hit)
    if(_hit EQUAL -1)
        message(FATAL_ERROR "xrCore: ${n} is not part of xrCore.vcxproj")
    endif()
endforeach()

set(LINUX_DIR ${XR_SRC}/Common/linux)
# the "realistic" shader set built into the engine (xrCore/ShaderSet.cpp)
set(SHADER_SET_DIR ${XR_SRC}/shaders_realistic)
file(GLOB_RECURSE SHADER_SET_FILES CONFIGURE_DEPENDS ${SHADER_SET_DIR}/*)
set(SHADER_SET_CPP ${CMAKE_CURRENT_BINARY_DIR}/shader_set_embedded.cpp)
add_custom_command(OUTPUT ${SHADER_SET_CPP}
    COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${SHADER_SET_DIR} -DOUT=${SHADER_SET_CPP} -P ${CMAKE_SOURCE_DIR}/cmake/embed_shaders.cmake
    DEPENDS ${SHADER_SET_FILES} ${CMAKE_SOURCE_DIR}/cmake/embed_shaders.cmake
    COMMENT "Embedding the realistic shader set")

add_library(xrCore SHARED ${XRCORE_SRC} ${SHADER_SET_CPP}
    ${LINUX_DIR}/io_compat.cpp ${LINUX_DIR}/path_resolve.cpp ${LINUX_DIR}/win32_file.cpp ${LINUX_DIR}/win32_system.cpp
    ${LINUX_DIR}/win32_text.cpp ${LINUX_DIR}/xrDebug_linux.cpp)
target_compile_definitions(xrCore PRIVATE XRCORE_EXPORTS PURE_ALLOC XR_SHADER_SET_EMBEDDED)
target_include_directories(xrCore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(xrCore PUBLIC xr_common SDL3::SDL3 TBB::tbb Iconv::Iconv PRIVATE pthread)

# kernel32 / user32 for Lua mods' FFI calls (Common/linux/winapi_ffi.cpp): loaded by ffi.load from the
# directory of libxrCore.so (script_storage.cpp), so it is built next to it.
add_library(xr_winapi SHARED ${LINUX_DIR}/winapi_ffi.cpp)
# xr_resolve_path & co. come from the libxrCore.so already in the game process (not linked: libxrCore
# needs symbols of the executable, so the shim could not be loaded on its own)
target_include_directories(xr_winapi PRIVATE ${LINUX_DIR})
target_link_libraries(xr_winapi PRIVATE SDL3::SDL3 Iconv::Iconv)
set_target_properties(xr_winapi PROPERTIES CXX_VISIBILITY_PRESET hidden LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
