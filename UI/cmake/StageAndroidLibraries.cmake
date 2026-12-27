#
# Copyright (c) 2026-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause
#

# Copies the shared libraries of the build to where the Android application packages them from, and removes those that
# the build no longer has. Run with cmake -P, given LIBRARY_DIRECTORY, OUTPUT_DIRECTORY and EXTRA_LIBRARIES.

file(MAKE_DIRECTORY "${OUTPUT_DIRECTORY}")

file(GLOB libraries LIST_DIRECTORIES false "${LIBRARY_DIRECTORY}/*.so")
list(APPEND libraries ${EXTRA_LIBRARIES})

set(staged_names)
foreach (library IN LISTS libraries)
    get_filename_component(name "${library}" NAME)
    list(APPEND staged_names "${name}")
    file(COPY_FILE "${library}" "${OUTPUT_DIRECTORY}/${name}" ONLY_IF_DIFFERENT)
endforeach()

file(GLOB previously_staged LIST_DIRECTORIES false "${OUTPUT_DIRECTORY}/*.so")
foreach (library IN LISTS previously_staged)
    get_filename_component(name "${library}" NAME)
    if (NOT name IN_LIST staged_names)
        file(REMOVE "${library}")
    endif()
endforeach()
