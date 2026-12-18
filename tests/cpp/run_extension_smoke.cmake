# Runs the built extension inside a throwaway headless Godot project so the test
# never writes into the repository's godot/ directory.
foreach(required IN ITEMS GODOT_EXECUTABLE EXTENSION_ROOT SMOKE_SOURCE_DIR SMOKE_BINARY_DIR EXTENSION_ARTIFACT SHADERS_SOURCE_DIR)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "Missing required variable: ${required}")
    endif()
endforeach()

if(NOT EXISTS "${EXTENSION_ARTIFACT}")
    message(FATAL_ERROR "Extension artifact not found: ${EXTENSION_ARTIFACT}")
endif()

file(REMOVE_RECURSE "${SMOKE_BINARY_DIR}")
file(MAKE_DIRECTORY "${SMOKE_BINARY_DIR}/bin")
file(COPY
    "${EXTENSION_ROOT}/just_godot.gdextension"
    "${SMOKE_SOURCE_DIR}/project.godot"
    "${SMOKE_SOURCE_DIR}/smoke.gd"
    DESTINATION "${SMOKE_BINARY_DIR}"
)
# W2.1: the translated shaders ride along so the smoke test can materialize
# ShaderMaterials (res://shaders/<name>.gdshader). .gdshader text resources
# load without an editor import pass (verified headless); the files are the
# decoded composition evidence and are copied, never modified.
file(COPY "${SHADERS_SOURCE_DIR}/" DESTINATION "${SMOKE_BINARY_DIR}/shaders")
file(COPY "${EXTENSION_ARTIFACT}" DESTINATION "${SMOKE_BINARY_DIR}/bin")

# Runtime-only startup reads .godot/extension_list.cfg to discover GDExtensions.
# Writing it directly avoids an editor import pass in headless smoke tests.
file(MAKE_DIRECTORY "${SMOKE_BINARY_DIR}/.godot")
file(WRITE "${SMOKE_BINARY_DIR}/.godot/extension_list.cfg" "res://just_godot.gdextension\n")

execute_process(
    COMMAND "${GODOT_EXECUTABLE}" --headless --path "${SMOKE_BINARY_DIR}" --script res://smoke.gd
    RESULT_VARIABLE smoke_exit
    OUTPUT_VARIABLE smoke_output
    ERROR_VARIABLE smoke_error
)

if(NOT smoke_exit EQUAL 0 OR NOT smoke_output MATCHES "JC_EXTENSION_SMOKE_OK")
    message(FATAL_ERROR
        "Extension smoke failed (exit ${smoke_exit}).\nSTDOUT:\n${smoke_output}\nSTDERR:\n${smoke_error}")
endif()

message(STATUS "Godot stdout:\n${smoke_output}")
if(NOT smoke_error STREQUAL "")
    message(STATUS "Godot stderr:\n${smoke_error}")
endif()
