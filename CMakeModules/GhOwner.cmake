# The owner's name in the Wii U SD folders (the release zip layout): the tile in wiiu/apps/<owner>_azahar/, the data
# in wiiu/<owner>/azahar/. Sets GH_OWNER_RESOLVED and GH_OWNER_SOURCE, first found of:
#   option      -DGH_OWNER=<name>
#   git config  git config gh.owner (repo-local, then global, then system config)
#   default     "githubdev"
# Only [a-z0-9_-], not empty. Build scripts pass the GH_OWNER variable as -DGH_OWNER=$GH_OWNER. A release is built
# with GH_OWNER = the publishing GitHub account (never "githubdev"):
# wiiu/tools/release-zip.py checks the owner recorded in the wuhb (gh-owner.txt in its content) against it.
# The code gets it as AZAHAR_GH_OWNER (src/common/wiiu/home.h). wiiu/tools/gh-owner.sh applies the same rules for
# the test scripts and reads the default from here.
# GH_OWNER_GIT_DIR: the checkout git is asked in (default: this source tree; set by the test).
set(GH_OWNER_DEFAULT "githubdev")
if (NOT CMAKE_SCRIPT_MODE_FILE)
    set(GH_OWNER "" CACHE STRING "Owner name in the Wii U SD folders (empty: git config gh.owner, else ${GH_OWNER_DEFAULT})")
endif()
if (NOT GH_OWNER_GIT_DIR)
    get_filename_component(GH_OWNER_GIT_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
endif()

set(GH_OWNER_RESOLVED "")
set(_gh_owner_note "")
if (GH_OWNER)
    set(GH_OWNER_RESOLVED "${GH_OWNER}")
    set(GH_OWNER_SOURCE "option")
else()
    find_program(_gh_owner_git git)
    if (_gh_owner_git)
        execute_process(COMMAND "${_gh_owner_git}" -c "safe.directory=*" -C "${GH_OWNER_GIT_DIR}" config --get gh.owner
                        OUTPUT_VARIABLE GH_OWNER_RESOLVED OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    else()
        set(_gh_owner_note ", no git here")
    endif()
    set(GH_OWNER_SOURCE "git config")
    if (NOT GH_OWNER_RESOLVED)
        set(GH_OWNER_RESOLVED "${GH_OWNER_DEFAULT}")
        set(GH_OWNER_SOURCE "default")
    endif()
endif()
if (NOT GH_OWNER_RESOLVED MATCHES "^[a-z0-9_-]+$")
    message(FATAL_ERROR "Wii U owner '${GH_OWNER_RESOLVED}' (from ${GH_OWNER_SOURCE}): "
                        "lower-case letters, digits, '_' and '-' only, not empty")
endif()
message(STATUS "Wii U owner: ${GH_OWNER_RESOLVED} (from ${GH_OWNER_SOURCE}${_gh_owner_note}): tile in "
               "wiiu/apps/${GH_OWNER_RESOLVED}_azahar/, data in wiiu/${GH_OWNER_RESOLVED}/azahar/")
if (GH_OWNER_SOURCE STREQUAL "default")
    message(STATUS "Wii U owner: set one with `git config gh.owner <name>` or -DGH_OWNER=<name>")
endif()
