# HDR video output through a Wayland subsurface (color-management-v1).
# Skipped when a dependency is missing.
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_HDR QUIET wayland-client wayland-egl egl)
pkg_check_modules(WAYLAND_PROTOCOLS QUIET wayland-protocols>=1.41)
find_program(WAYLAND_SCANNER wayland-scanner)

if (WAYLAND_HDR_FOUND AND WAYLAND_PROTOCOLS_FOUND AND WAYLAND_SCANNER)
    message(STATUS "Wayland HDR output: enabled")
    pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
    set(WAYLAND_HDR_DIR ${CMAKE_BINARY_DIR}/wayland-protocols)
    file(MAKE_DIRECTORY ${WAYLAND_HDR_DIR})

    foreach (protocol staging/color-management/color-management-v1 stable/viewporter/viewporter)
        get_filename_component(name ${protocol} NAME)
        set(xml ${WAYLAND_PROTOCOLS_DIR}/${protocol}.xml)
        set(header ${WAYLAND_HDR_DIR}/${name}-client-protocol.h)
        set(code ${WAYLAND_HDR_DIR}/${name}-protocol.c)
        add_custom_command(OUTPUT ${header} ${code}
            COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${header}
            COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${code}
            DEPENDS ${xml}
            VERBATIM
        )
        list(APPEND MAIN_SRC ${header} ${code})
    endforeach ()

    list(APPEND APP_PLATFORM_INCLUDE ${WAYLAND_HDR_DIR} ${WAYLAND_HDR_INCLUDE_DIRS})
    list(APPEND APP_PLATFORM_LIB ${WAYLAND_HDR_LINK_LIBRARIES})
    list(APPEND APP_PLATFORM_OPTION -DUSE_WAYLAND_HDR)
else ()
    message(STATUS "Wayland HDR output: disabled, needs wayland-client, wayland-egl, egl, wayland-scanner and wayland-protocols >= 1.41")
endif ()
