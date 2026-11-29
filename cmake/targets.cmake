# gc-webgpu: runs at the end of Dolphin's top-level CMakeLists (deferred from inject.cmake).
# Adds our front end and adjusts a few Dolphin targets, without editing Dolphin's files.
set(DOLPHIN_SRC "${CMAKE_SOURCE_DIR}/Source/Core")

# DriverDetails.cpp has no branch for an unknown OS; any value will do (it is only used for
# OpenGL/Vulkan driver bug lists, which we never consult).
set_source_files_properties("${DOLPHIN_SRC}/VideoCommon/DriverDetails.cpp"
  TARGET_DIRECTORY videocommon PROPERTIES COMPILE_DEFINITIONS "__linux__=1")

# The emulated Ethernet adapter's header only declares its members for a list of known systems
# (it tests the bare macro WIN32, which nothing else in the core looks at); the arcade
# media-board code wants any POSIX system from its own list.
target_compile_definitions(core PRIVATE WIN32=1)
set_source_files_properties("${DOLPHIN_SRC}/Core/HW/DVD/AMMediaboard.cpp"
  TARGET_DIRECTORY core PROPERTIES COMPILE_DEFINITIONS "__HAIKU__=1")

# ...but LZO's headers do look at WIN32, so take it away again from the two files that use LZO.
set_source_files_properties("${DOLPHIN_SRC}/Core/NetPlayCommon.cpp" "${DOLPHIN_SRC}/Core/State.cpp"
  TARGET_DIRECTORY core PROPERTIES COMPILE_OPTIONS "-UWIN32")

# Software renderer: swap its OpenGL presenter for ours (hands frames to the page).
get_target_property(_sw_sources videosoftware SOURCES)
list(REMOVE_ITEM _sw_sources SWOGLWindow.cpp)
set_property(TARGET videosoftware PROPERTY SOURCES ${_sw_sources})
target_sources(videosoftware PRIVATE "${GCW_DIR}/src/SWWindowWeb.cpp")
target_include_directories(videosoftware PRIVATE "${GCW_DIR}/src")

file(GLOB GCW_SOURCES CONFIGURE_DEPENDS "${GCW_DIR}/src/*.cpp")
list(REMOVE_ITEM GCW_SOURCES "${GCW_DIR}/src/SWWindowWeb.cpp")
file(GLOB GCW_AUDIO_SOURCES CONFIGURE_DEPENDS "${GCW_DIR}/audio/*.cpp")
add_executable(gcweb ${GCW_SOURCES} ${GCW_AUDIO_SOURCES} "${GCW_DIR}/src/stubs/libc_stubs.c")
# libusb: add a do-nothing backend (compiled inside the libusb target so it sees libusb's internals).
target_sources(usb PRIVATE "${GCW_DIR}/src/stubs/libusb_backend.c")
set_target_properties(gcweb PROPERTIES
  CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
  OUTPUT_NAME dolphin
  RUNTIME_OUTPUT_DIRECTORY "${GCW_DIR}/web")
target_include_directories(gcweb PRIVATE "${GCW_DIR}/src")
target_link_libraries(gcweb PRIVATE core uicommon videocommon videosoftware videonull inputcommon audiocommon common fmt::fmt)
target_link_options(gcweb PRIVATE
  -pthread -O2
  -sPROXY_TO_PTHREAD=1 -sEXIT_RUNTIME=0
  -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createDolphin -sENVIRONMENT=worker
  -sINITIAL_MEMORY=335544320 -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=1073741824 -sIMPORTED_MEMORY=1
  -sSTACK_SIZE=4194304 -sDEFAULT_PTHREAD_STACK_SIZE=4194304
  -sALLOW_TABLE_GROWTH=1 -Wl,--wrap=mmap
  # our WebAssembly translator CPU core answers JitInterface::InitJitCore for its own id (src/WasmJit.cpp)
  -Wl,--wrap=_ZN12JitInterface11InitJitCoreEN7PowerPC7CPUCoreE
  -Wl,--wrap=_ZN4Fifo11FifoManager7SyncGPUENS_13SyncGPUReasonEb  # profiling marker (src/main.cpp)
  # sound goes to the page instead of a desktop audio system (audio/WebAudioStream.cpp)
  -Wl,--wrap=_ZN11AudioCommon15InitSoundStreamERN4Core6SystemE
  -sFORCE_FILESYSTEM=1 -lworkerfs.js
  -sEXPORTED_RUNTIME_METHODS=FS,WORKERFS,wasmMemory,stringToNewUTF8,UTF8ToString,addFunction,wasmTable
  "-sEXPORTED_FUNCTIONS=_main,_malloc,_free,_gc_shared,_gc_command,_gc_audio"
  --js-library "${GCW_DIR}/src/library.js")
set_property(TARGET gcweb APPEND PROPERTY LINK_DEPENDS "${GCW_DIR}/src/library.js")
