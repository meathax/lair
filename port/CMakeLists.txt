cmake_minimum_required(VERSION 3.20)
project(Lair VERSION 1.0.2 LANGUAGES C CXX DESCRIPTION "Lair (PS3, BCUS98112) recompiled for Windows")
# The game's code is NOT in this folder. tools/lift_ppu.py and lift_spu.py make it from your own disc into LIFT_DIR
# (ppu/ and spu_mix/); see README.md. Only this project's own source and the MIT ps3recomp-ce runtime (sdk/) live here.

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "Lair needs clang-cl (the lifted code uses __int128, musttail and __atomic builtins)")
endif()

set(PS3RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
set(LIFT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../work/lift" CACHE PATH "Lifter output: ppu/ and spu/")
get_filename_component(LIFT_DIR "${LIFT_DIR}" ABSOLUTE)
set(PPU_DIR "${LIFT_DIR}/ppu")
set(SPU_DIR "${LIFT_DIR}/spu_mix")
option(LAIR_DEV "Developer build: symbols, console, diagnostics harness; OFF: the form for players" ON)
set(LAIR_X86_LEVEL "x86-64-v3" CACHE STRING "-march for the port, the lifted code and the runtime's SPU code")

if(NOT EXISTS "${PPU_DIR}/ppu_recomp.h")
    message(FATAL_ERROR "No ppu_recomp.h in ${PPU_DIR}: run port/tools/lift_ppu.py on your own EBOOT first (README.md)")
endif()

set(PS3RECOMP_DEBUG_INFO ${LAIR_DEV} CACHE BOOL "" FORCE)
if(NOT LAIR_DEV)
    # A player's PC need not have the Visual C++ runtime. The Vulkan SDK's libraries are made for the DLL runtime and would
    # not link with this; without the SDK the toolkit's Vulkan renderer, which Lair does not use, is left out.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    unset(ENV{VULKAN_SDK})
endif()
# Keep the build machine's paths out of the binary.
add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/clang:-fmacro-prefix-map=${CMAKE_SOURCE_DIR}=.>")
# Profile-guided build (scripts/pgo.sh): GEN counts what runs, a .profdata file made from that lays the hot code out together.
set(LAIR_PGO "" CACHE STRING "empty, GEN, or the path of a .profdata file")
if(LAIR_PGO STREQUAL "GEN")
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-generate>")
    add_compile_definitions(LAIR_PGO_GEN)
    get_filename_component(LLVM_BIN "${CMAKE_CXX_COMPILER}" DIRECTORY)
    file(GLOB LLVM_RT "${LLVM_BIN}/../lib/clang/*/lib/windows")
    link_directories(${LLVM_RT})
elseif(LAIR_PGO)
    # A copy named after its content: with the same path a new profile would leave every command, and so every object, as it was.
    file(SHA256 "${LAIR_PGO}" PGO_HASH)
    string(SUBSTRING "${PGO_HASH}" 0 12 PGO_HASH)
    file(GLOB PGO_OLD "${CMAKE_BINARY_DIR}/pgo-*.profdata")
    list(REMOVE_ITEM PGO_OLD "${CMAKE_BINARY_DIR}/pgo-${PGO_HASH}.profdata")
    if(PGO_OLD)
        file(REMOVE ${PGO_OLD})
    endif()
    configure_file("${LAIR_PGO}" "${CMAKE_BINARY_DIR}/pgo-${PGO_HASH}.profdata" COPYONLY)
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-use=${CMAKE_BINARY_DIR}/pgo-${PGO_HASH}.profdata>")
endif()
add_subdirectory("${PS3RECOMP_DIR}" "${CMAKE_BINARY_DIR}/sdk" EXCLUDE_FROM_ALL)
target_compile_options(ps3recomp_runtime PRIVATE /w)
# SPU code runs with the SPU's own rounding (toward zero), so its float instructions are the host's (runtime/spu/spu_helpers.h).
target_compile_definitions(ps3recomp_runtime PRIVATE SPU_FLOAT_MXCSR)
# The big levels use several thousand textures; a smaller cache decodes them again every frame.
target_compile_definitions(ps3recomp_runtime PRIVATE RSX_DRAW_ENGINE_TEXTURE_CACHE=8192)
# These two set that rounding and need the lifted code's CPU level for it: without AVX2 and FMA spu_helpers.h leaves it out,
# and every SPU job runs with the host's rounding. The rest of the runtime stays as it is: AVX2 gains nothing in the vertex
# code and costs the texture hash (eng_bytes_hash) a third of its speed.
set_property(SOURCE "${PS3RECOMP_DIR}/runtime/spu/spu_channels.c" "${PS3RECOMP_DIR}/runtime/spu/spu_interp.c"
    TARGET_DIRECTORY ps3recomp_runtime APPEND PROPERTY COMPILE_OPTIONS
    -march=${LAIR_X86_LEVEL} /clang:-ffp-contract=off /clang:-frounding-math)
# Vectorize masked fragment instruction comparisons and constant loads at
# the game's CPU target. Keep the texture hash on its existing target.
set_property(SOURCE "${PS3RECOMP_DIR}/libs/video/rsx_fp_decompiler.c"
    TARGET_DIRECTORY ps3recomp_runtime APPEND PROPERTY COMPILE_OPTIONS
    -march=${LAIR_X86_LEVEL} /clang:-ffp-contract=off)

# --- firmware import table ---------------------------------------------------
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(HLE_NID_TABLE "${CMAKE_CURRENT_BINARY_DIR}/ppu_hle_nids.cpp")
file(GLOB_RECURSE HLE_NID_SOURCES CONFIGURE_DEPENDS "${PS3RECOMP_DIR}/libs/*.c")
set(HLE_NID_SOURCE_LIST "${CMAKE_CURRENT_BINARY_DIR}/hle_nid_sources.txt")
file(GENERATE OUTPUT "${HLE_NID_SOURCE_LIST}" CONTENT "${HLE_NID_SOURCES}\n")
add_custom_command(OUTPUT "${HLE_NID_TABLE}"
    COMMAND "${Python3_EXECUTABLE}" "${PS3RECOMP_DIR}/tools/gen_hle_nids.py" --out "${HLE_NID_TABLE}" --all
    DEPENDS "${PS3RECOMP_DIR}/tools/gen_hle_nids.py" "${PS3RECOMP_DIR}/tools/nid_database.py"
            ${HLE_NID_SOURCES} "${HLE_NID_SOURCE_LIST}"
    COMMENT "Generating the firmware import table")

set(LAIR_INCLUDES "${PPU_DIR}" "${PS3RECOMP_DIR}/include" "${PS3RECOMP_DIR}/runtime/ppu" "${PS3RECOMP_DIR}/runtime/spu"
    "${PS3RECOMP_DIR}/runtime/memory" "${PS3RECOMP_DIR}/runtime/syscalls" "${PS3RECOMP_DIR}/runtime/platform"
    "${PS3RECOMP_DIR}/libs/video" "${PS3RECOMP_DIR}/libs/input" "${PS3RECOMP_DIR}/libs/system"
    "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/include")
set(DBG "")
if(LAIR_DEV)
    set(DBG /Z7)
endif()

# --- lifted PPU code -----------------------------------------------------------
file(GLOB PPU_SOURCES CONFIGURE_DEPENDS "${PPU_DIR}/*.cpp")
add_library(lair_ppu OBJECT ${PPU_SOURCES})
target_include_directories(lair_ppu PRIVATE ${LAIR_INCLUDES})
# The lifted code emits shared range checks for stack frames and runs of
# related accesses. Use the runtime's page flags for those checks, keeping
# watched pages, SPU reservations and GCM registers on the slow path.
option(LAIR_PPU_PAGE_VM "Use grouped page checks in lifted PPU code" ON)
if(LAIR_PPU_PAGE_VM)
    target_compile_definitions(lair_ppu PRIVATE PPU_INLINE_VM)
endif()
target_compile_options(lair_ppu PRIVATE /w /bigobj /Zc:tlsGuards- -march=${LAIR_X86_LEVEL} -fno-strict-aliasing
    /clang:-fwrapv /clang:-ffp-contract=off /clang:-fno-math-errno)

# --- lifted SPU code -----------------------------------------------------------
file(GLOB SPU_LIFTED CONFIGURE_DEPENDS "${SPU_DIR}/lair_job_pm/spu_recomp.c" "${SPU_DIR}/jobmods/*/spu_recomp.c")
add_library(lair_spu OBJECT ${SPU_LIFTED} "${PS3RECOMP_DIR}/runtime/spu/spu_dispatch_mt.c" "${PS3RECOMP_DIR}/runtime/spu/spu_regcache.c"
    "${SPU_DIR}/pm_register.c" "${SPU_DIR}/jobmods/jobmods_register.c")
target_include_directories(lair_spu PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${PS3RECOMP_DIR}/runtime/spu" "${PS3RECOMP_DIR}/include")
target_compile_definitions(lair_spu PRIVATE SPU_USE_DISPATCH_MT SPU_FLOAT_MXCSR)
target_compile_options(lair_spu PRIVATE /w /bigobj /GS- -march=${LAIR_X86_LEVEL} -fno-strict-aliasing
    /clang:-fwrapv /clang:-fno-math-errno /clang:-frounding-math ${DBG})

# --- the port ------------------------------------------------------------------
set(SCAFFOLD "${PS3RECOMP_DIR}/runtime/ppu/ppu_loader.cpp" "${PS3RECOMP_DIR}/runtime/ppu/ppu_hle.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_fs.cpp" "${PS3RECOMP_DIR}/runtime/ppu/ppu_sysprx.cpp")
file(GLOB PORT_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")
option(LAIR_BOOT_HARNESS "Use the SDK's instrumented boot harness as main()" OFF)
if(LAIR_BOOT_HARNESS)
    list(FILTER PORT_SOURCES EXCLUDE REGEX "/(main|frame_clock|crash)\\.cpp$")
    list(APPEND PORT_SOURCES "${PS3RECOMP_DIR}/runtime/ppu/tests/boot_main.cpp")
endif()
set(IMGUI "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui")
set(ZLIB "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib")
enable_language(RC)
file(GLOB RES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/res/*.ico" "${CMAKE_CURRENT_SOURCE_DIR}/res/launcher/*.jpg")
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/res/lair.rc" PROPERTIES OBJECT_DEPENDS "${RES}")
# (the linker merges lair.manifest with its own; in lair.rc it would be a second one)
set(THIRD "${CMAKE_CURRENT_SOURCE_DIR}/res/lair.rc" "${CMAKE_CURRENT_SOURCE_DIR}/res/lair.manifest" "${IMGUI}/imgui.cpp" "${IMGUI}/imgui_draw.cpp" "${IMGUI}/imgui_tables.cpp" "${IMGUI}/imgui_widgets.cpp" "${IMGUI}/backends/imgui_impl_dx12.cpp"
    "${ZLIB}/adler32.c" "${ZLIB}/crc32.c" "${ZLIB}/inffast.c" "${ZLIB}/inflate.c" "${ZLIB}/inftrees.c" "${ZLIB}/zutil.c")
add_executable(Lair ${PORT_SOURCES} ${THIRD} ${SCAFFOLD} "${HLE_NID_TABLE}" $<TARGET_OBJECTS:lair_ppu> $<TARGET_OBJECTS:lair_spu>)
target_include_directories(Lair PRIVATE ${LAIR_INCLUDES} "${IMGUI}")
target_compile_options(Lair PRIVATE $<$<COMPILE_LANGUAGE:C,CXX>:/w;/bigobj;-march=${LAIR_X86_LEVEL};-fno-strict-aliasing;/clang:-fwrapv;${DBG}>)
# (the one file that must run on every processor)
set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/cpu_check.c" APPEND PROPERTY COMPILE_OPTIONS -march=x86-64)
target_compile_definitions(Lair PRIVATE _CRT_SECURE_NO_WARNINGS $<$<BOOL:${LAIR_DEV}>:LAIR_DEV>)
target_link_libraries(Lair PRIVATE ps3recomp_runtime dbghelp user32 gdi32 winmm d3d12 dxgi
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/lib/SDL3.lib" delayimp)
set_target_properties(Lair PROPERTIES LINKER_LANGUAGE CXX)
# (Windows N has no Media Foundation: main.cpp says so, where the loader would only refuse to start the program)
target_link_options(Lair PRIVATE /OPT:REF /STACK:16777216 /DELAYLOAD:SDL3.dll /DELAYLOAD:MFPlat.DLL /DELAYLOAD:MFReadWrite.dll)
add_custom_command(TARGET Lair POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/lib/SDL3.dll" "$<TARGET_FILE_DIR:Lair>")
if(LAIR_DEV)
    target_link_options(Lair PRIVATE /DEBUG /PDBALTPATH:Lair.pdb)
else()
    set_target_properties(Lair PROPERTIES WIN32_EXECUTABLE ON)      # no console window; what it prints goes to data/logs/lair.log
    target_link_options(Lair PRIVATE /ENTRY:mainCRTStartup)
endif()
