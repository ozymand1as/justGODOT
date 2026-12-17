cmake_minimum_required(VERSION 3.25)

project(just_godot VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Pinned toolchain dependencies. Never point these at floating branches.
set(JC_GODOT_CPP_COMMIT "714c9e2c165db2dcb7e6ea57e62a04204d3cfbfa" CACHE STRING
    "Exact godot-cpp commit (tag godot-4.4-stable)")
set(JC_CATCH2_TAG "v3.7.1" CACHE STRING "Exact Catch2 release tag")

include(FetchContent)

# Keep godot-cpp headers quiet under our warning flags.
set(GODOTCPP_SYSTEM_HEADERS ON CACHE BOOL "Expose godot-cpp headers as SYSTEM" FORCE)

FetchContent_Declare(
    godot-cpp
    GIT_REPOSITORY https://github.com/godotengine/godot-cpp.git
    GIT_TAG ${JC_GODOT_CPP_COMMIT}
    GIT_PROGRESS TRUE
)
FetchContent_MakeAvailable(godot-cpp)

# Core domain code is engine-independent so unit tests stay fast and standalone.
add_library(jc_core STATIC
    src/core/jc_error.cpp
    src/core/provenance.cpp
)
target_include_directories(jc_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")

function(jc_enable_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()
jc_enable_warnings(jc_core)

# Archive layer: pc.tab table, cumulative pc*.arc mapping, SARC v4 containers
# and the combined read-only reader/store. Engine-independent like jc_core.
add_library(jc_archive STATIC
    src/archive/pc_tab_reader.cpp
    src/archive/sarc_reader.cpp
    src/archive/archive_reader.cpp
    src/archive/asset_store.cpp
    src/archive/raw_property_reader.cpp
)
target_include_directories(jc_archive PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_archive PUBLIC jc_core)
jc_enable_warnings(jc_archive)

# Asset decoders: engine-independent DDS/BMP/TGA texture decoding, RBMDL
# geometry reading, `.lod`/`.blo`/`.cgd` world-instance reading, `.ee`/`.epe`
# entity prototype decoding and the GlobalHeights terrain heightfield for the
# import pipeline (docs/implementation-plan.md section 3.2, assets/).
# prototype_reader builds on the archive-layer Raw Property reader (same
# pattern as jc_mission), so jc_assets links jc_archive.
add_library(jc_assets STATIC
    src/assets/texture_decoder.cpp
    src/assets/rbm_model_reader.cpp
    src/assets/lod_reader.cpp
    src/assets/blo_reader.cpp
    src/assets/terrain_reader.cpp
    src/assets/terrain_chunk_reader.cpp
    src/assets/skeleton_reader.cpp
    src/assets/anim_reader.cpp
    src/assets/audio_bank_reader.cpp
    src/assets/rds_reader.cpp
    src/assets/prototype_reader.cpp
)
target_include_directories(jc_assets PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_assets PUBLIC jc_core jc_archive)
jc_enable_warnings(jc_assets)

# Mission definitions: decodes mission `.bl` Raw Property payloads into
# typed MissionDefinition objects for the well-documented A1M1 classes and the
# mission CSV text table (mission_csv.cpp) into MissionCsvTable (docs/
# implementation-plan.md sections 3.2 and 6.3, M6; docs/decoding-reference.md
# sections 8.1/8.2/8.2.1/2.8). mission_runtime.cpp is the deterministic
# native-reimplementation mission VM (MissionRuntime: typed MissionToken in,
# WorldCommand out; plan sections 6.3/9.3, decoding-reference 8.3).
# Engine-independent like jc_core; builds on the archive-layer Raw Property
# reader, so it links jc_archive (which pulls jc_core in through its own
# PUBLIC dependency).
add_library(jc_mission STATIC
    src/mission/mission_reader.cpp
    src/mission/mission_csv.cpp
    src/mission/mission_runtime.cpp
)
target_include_directories(jc_mission PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_mission PUBLIC jc_archive)
jc_enable_warnings(jc_mission)

# Physics: the M8 tagged PFX graph reader (docs/implementation-plan.md section
# 3.2 physics/pfx_reader, sections 3.4/10 and milestone M8;
# docs/decoding-reference.md section 7.1). Pure and engine-independent like
# jc_core: `.pfx`/`.pfs` byte payloads parse into typed object graphs with raw
# payload spans; member interpretation (sections 7.2-7.6) is deferred to later
# steps, so this library only needs jc_core (errors + provenance).
add_library(jc_physics STATIC
    src/physics/pfx_reader.cpp
)
target_include_directories(jc_physics PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_physics PUBLIC jc_core)
jc_enable_warnings(jc_physics)

# Thin GDExtension wrapper compiled against the pinned godot-cpp bindings.
# The mesh bridge (src/extension/mesh_bridge.cpp) turns parsed RBMDL into
# ArrayMesh resources, the terrain bridge (src/extension/terrain_bridge.cpp)
# turns a decoded GlobalHeights heightfield into the shared drawn/collision
# terrain patch mesh, the texture bridge
# (src/extension/texture_bridge.cpp) decodes DDS/BMP/TGA image bytes with
# jc_decode_image and resolves material texture slots, and the world assembler
# (src/extension/world_assembler.cpp) assembles the beach-frame scene graph
# from `.blo`/`.lod`/`.rbm` byte spans; jc_assets supplies jc_parse_rbm, the
# terrain heightfield reader and the texture decoder and pulls jc_core in
# through its own PUBLIC dependency.
add_library(just_godot SHARED
    src/extension/jc_extension.cpp
    src/extension/mesh_bridge.cpp
    src/extension/terrain_bridge.cpp
    src/extension/texture_bridge.cpp
    src/extension/world_assembler.cpp
    src/extension/register_types.cpp
)
jc_enable_warnings(just_godot)
target_compile_definitions(just_godot PRIVATE
    JC_EXTENSION_VERSION="${PROJECT_VERSION}"
    JC_GODOT_CPP_COMMIT="${JC_GODOT_CPP_COMMIT}"
    JC_BUILD_TYPE="$<CONFIG>"
)
target_link_libraries(just_godot PRIVATE
    jc_assets
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

# Godot loads the binary from godot/bin/; the path is listed in
# godot/just_godot.gdextension. Binaries are build output and stay untracked.
set(JC_EXTENSION_OUTPUT_DIR "${CMAKE_SOURCE_DIR}/godot/bin")
if(APPLE)
    set(JC_EXTENSION_OUTPUT_NAME "just_godot.macos")
    set(JC_EXTENSION_ARTIFACT "${JC_EXTENSION_OUTPUT_DIR}/libjust_godot.macos.dylib")
elseif(WIN32)
    set(JC_EXTENSION_OUTPUT_NAME "just_godot.windows")
    set(JC_EXTENSION_ARTIFACT "${JC_EXTENSION_OUTPUT_DIR}/just_godot.windows.dll")
elseif(UNIX)
    set(JC_EXTENSION_OUTPUT_NAME "just_godot.linux")
    set(JC_EXTENSION_ARTIFACT "${JC_EXTENSION_OUTPUT_DIR}/libjust_godot.linux.so")
else()
    message(FATAL_ERROR "Unsupported platform for GDExtension output")
endif()

set_target_properties(just_godot PROPERTIES
    OUTPUT_NAME "${JC_EXTENSION_OUTPUT_NAME}"
    LIBRARY_OUTPUT_DIRECTORY "${JC_EXTENSION_OUTPUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_DEBUG "${JC_EXTENSION_OUTPUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE "${JC_EXTENSION_OUTPUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO "${JC_EXTENSION_OUTPUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${JC_EXTENSION_OUTPUT_DIR}"
)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests/cpp)
endif()
