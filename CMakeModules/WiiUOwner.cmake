# The owner's name in the Wii U SD folders (the release zip layout): the tile in wiiu/apps/<owner>_azahar/, the data
# in wiiu/<owner>/azahar/. Sets WIIU_OWNER_RESOLVED and WIIU_OWNER_SOURCE, first found of:
#   option      -DWIIU_OWNER=<name>
#   git config  git config wiiu.owner (repo-local, then global, then system config)
#   origin      the GitHub owner in the origin remote's URL (https://github.com/<owner>/<repo>[.git] or
#               git@github.com:<owner>/<repo>[.git]), lower-cased; skipped for the upstream project (below)
#   default     "dev" (plain local builds; wiiu/tools/release-zip.py refuses it)
# Only [a-z0-9_-], not empty, from every source. The code gets it as AZAHAR_WIIU_OWNER (src/common/wiiu/home.h).
# wiiu/tools/wiiu-owner.sh applies the same rules for the scripts and reads the two constants below from here.
# WIIU_OWNER_GIT_DIR: the checkout git is asked in (default: this source tree; set by the test).
set(WIIU_OWNER_DEFAULT "dev")
set(WIIU_OWNER_UPSTREAM "azahar-emu")
if (NOT CMAKE_SCRIPT_MODE_FILE)
    set(WIIU_OWNER "" CACHE STRING "Owner name in the Wii U SD folders (empty: git config wiiu.owner, else origin's GitHub owner, else ${WIIU_OWNER_DEFAULT})")
endif()
if (NOT WIIU_OWNER_GIT_DIR)
    get_filename_component(WIIU_OWNER_GIT_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
endif()

set(WIIU_OWNER_RESOLVED "")
set(_wiiu_owner_note "")
if (WIIU_OWNER)
    set(WIIU_OWNER_RESOLVED "${WIIU_OWNER}")
    set(WIIU_OWNER_SOURCE "option")
else()
    find_program(_wiiu_owner_git git)
    if (NOT _wiiu_owner_git)
        set(_wiiu_owner_note " (no git here)")
    else()
        execute_process(COMMAND "${_wiiu_owner_git}" -c "safe.directory=*" -C "${WIIU_OWNER_GIT_DIR}" config --get wiiu.owner
                        OUTPUT_VARIABLE WIIU_OWNER_RESOLVED OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        set(WIIU_OWNER_SOURCE "git config")
        if (NOT WIIU_OWNER_RESOLVED)
            execute_process(COMMAND "${_wiiu_owner_git}" -c "safe.directory=*" -C "${WIIU_OWNER_GIT_DIR}" config --get remote.origin.url
                            OUTPUT_VARIABLE _wiiu_owner_url OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
            if (_wiiu_owner_url MATCHES "^(https://github\\.com/|git@github\\.com:)([^/]+)/[^/]+$")
                string(TOLOWER "${CMAKE_MATCH_2}" _wiiu_owner_origin)
                if (_wiiu_owner_origin STREQUAL WIIU_OWNER_UPSTREAM)
                    set(_wiiu_owner_note " (origin is the upstream ${WIIU_OWNER_UPSTREAM}: skipped)")
                else()
                    set(WIIU_OWNER_RESOLVED "${_wiiu_owner_origin}")
                    set(WIIU_OWNER_SOURCE "origin")
                endif()
            endif()
        endif()
    endif()
    if (NOT WIIU_OWNER_RESOLVED)
        set(WIIU_OWNER_RESOLVED "${WIIU_OWNER_DEFAULT}")
        set(WIIU_OWNER_SOURCE "default")
    endif()
endif()
if (NOT WIIU_OWNER_RESOLVED MATCHES "^[a-z0-9_-]+$")
    message(FATAL_ERROR "Wii U owner '${WIIU_OWNER_RESOLVED}' (from ${WIIU_OWNER_SOURCE}): "
                        "lower-case letters, digits, '_' and '-' only, not empty")
endif()
message(STATUS "Wii U owner: ${WIIU_OWNER_RESOLVED} (from ${WIIU_OWNER_SOURCE}${_wiiu_owner_note}): tile in "
               "wiiu/apps/${WIIU_OWNER_RESOLVED}_azahar/, data in wiiu/${WIIU_OWNER_RESOLVED}/azahar/")
if (WIIU_OWNER_SOURCE STREQUAL "default")
    message(STATUS "Wii U owner: set yours with `git config wiiu.owner <name>` or -DWIIU_OWNER=<name>")
endif()
