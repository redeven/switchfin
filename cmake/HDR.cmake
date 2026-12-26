# HDR video output through a Wayland subsurface (color-management-v1) on desktops
# and through gamescope-swapchain in the Gaming Mode of SteamOS.
# Skipped when a dependency is missing.
find_package(PkgConfig REQUIRED)
pkg_check_modules(HDR_OUTPUT QUIET wayland-client wayland-egl egl)
pkg_check_modules(GAMESCOPE_HDR QUIET gbm>=21.3 libdrm x11)
pkg_check_modules(WAYLAND_PROTOCOLS QUIET wayland-protocols>=1.41)
find_program(WAYLAND_SCANNER wayland-scanner)

if (HDR_OUTPUT_FOUND AND WAYLAND_PROTOCOLS_FOUND AND WAYLAND_SCANNER)
    message(STATUS "Wayland HDR output: enabled")
    pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
    set(HDR_PROTOCOLS
        ${WAYLAND_PROTOCOLS_DIR}/staging/color-management/color-management-v1.xml
        ${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml
    )
    list(APPEND APP_PLATFORM_OPTION -DUSE_HDR_OUTPUT)

    if (GAMESCOPE_HDR_FOUND)
        message(STATUS "Gamescope HDR output: enabled")
        list(APPEND HDR_PROTOCOLS
            ${WAYLAND_PROTOCOLS_DIR}/stable/linux-dmabuf/linux-dmabuf-v1.xml
            ${PROJECT_SOURCE_DIR}/app/platform/linux/gamescope-swapchain.xml
        )
        list(APPEND APP_PLATFORM_INCLUDE ${GAMESCOPE_HDR_INCLUDE_DIRS})
        list(APPEND APP_PLATFORM_LIB ${GAMESCOPE_HDR_LINK_LIBRARIES})
        list(APPEND APP_PLATFORM_OPTION -DUSE_GAMESCOPE_HDR)
    else ()
        message(STATUS "Gamescope HDR output: disabled, needs gbm >= 21.3, libdrm and x11")
    endif ()

    set(HDR_PROTOCOLS_DIR ${CMAKE_BINARY_DIR}/wayland-protocols)
    file(MAKE_DIRECTORY ${HDR_PROTOCOLS_DIR})
    foreach (xml ${HDR_PROTOCOLS})
        get_filename_component(name ${xml} NAME_WE)
        set(header ${HDR_PROTOCOLS_DIR}/${name}-client-protocol.h)
        set(code ${HDR_PROTOCOLS_DIR}/${name}-protocol.c)
        add_custom_command(OUTPUT ${header} ${code}
            COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${header}
            COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${code}
            DEPENDS ${xml}
            VERBATIM
        )
        list(APPEND MAIN_SRC ${header} ${code})
    endforeach ()

    list(APPEND APP_PLATFORM_INCLUDE ${HDR_PROTOCOLS_DIR} ${HDR_OUTPUT_INCLUDE_DIRS})
    list(APPEND APP_PLATFORM_LIB ${HDR_OUTPUT_LINK_LIBRARIES})
else ()
    message(STATUS "Wayland HDR output: disabled, needs wayland-client, wayland-egl, egl, wayland-scanner and wayland-protocols >= 1.41")
endif ()
