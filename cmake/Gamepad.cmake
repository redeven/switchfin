# Gamepad input through SDL3 events, GLFW polling misses taps shorter than a frame

find_package(SDL3 CONFIG QUIET)

if (SDL3_FOUND)
    message(STATUS "SDL3 gamepad input: enabled")
    find_program(PATCH_EXECUTABLE patch REQUIRED)
    set(GAMEPAD_PATCH ${CMAKE_CURRENT_SOURCE_DIR}/library/patches/borealis-gamepad-source.patch)

    execute_process(COMMAND ${PATCH_EXECUTABLE} -p1 --reverse --force --dry-run -i ${GAMEPAD_PATCH}
        WORKING_DIRECTORY ${BOREALIS_DIR}
        RESULT_VARIABLE GAMEPAD_PATCH_MISSING
        OUTPUT_QUIET ERROR_QUIET)
    if (GAMEPAD_PATCH_MISSING)
        # The dry run keeps a stale patch from leaving borealis half patched
        foreach (dry_run --dry-run "")
            execute_process(COMMAND ${PATCH_EXECUTABLE} -p1 --forward ${dry_run} -i ${GAMEPAD_PATCH}
                WORKING_DIRECTORY ${BOREALIS_DIR}
                RESULT_VARIABLE GAMEPAD_PATCH_RESULT
                OUTPUT_VARIABLE GAMEPAD_PATCH_OUTPUT
                ERROR_VARIABLE GAMEPAD_PATCH_OUTPUT)
            if (GAMEPAD_PATCH_RESULT)
                message(FATAL_ERROR "${GAMEPAD_PATCH} does not apply to borealis:\n${GAMEPAD_PATCH_OUTPUT}")
            endif ()
        endforeach ()
    endif ()

    list(APPEND APP_PLATFORM_OPTION -DUSE_SDL3_GAMEPAD)
    list(APPEND APP_PLATFORM_LIB SDL3::SDL3)
else ()
    message(STATUS "SDL3 gamepad input: disabled, needs SDL3")
endif ()
