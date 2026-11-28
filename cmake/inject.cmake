# gc-webgpu: included by CMake right after Dolphin's project() call (see configure.sh).
# Everything needed to build Dolphin for WebAssembly without editing its source tree goes here.
get_filename_component(GCW_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# zlib-ng: Emscripten reports the host as x86, so skip its hand-written x86 code paths.
set(WITH_OPTIM OFF CACHE BOOL "" FORCE)

# Force-included into every C++ file: small portability shims (see src/compat.h).
include_directories("${CMAKE_SOURCE_DIR}/Externals/SFML/SFML/include")
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include \"${GCW_DIR}/src/compat.h\">")

# Our front end + video backend are added once Dolphin's own targets exist.
if(EXISTS "${GCW_DIR}/cmake/targets.cmake")
  cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL include "${GCW_DIR}/cmake/targets.cmake")
endif()
