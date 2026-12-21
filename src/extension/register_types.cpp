#include "extension/actor_bridge.hpp"
#include "extension/ai_bridge.hpp"
#include "extension/character_bridge.hpp"
#include "extension/frontend_art_bridge.hpp"
#include "extension/game_bridge.hpp"
#include "extension/game_content.hpp"
#include "extension/hud_art_bridge.hpp"
#include "extension/jc_extension.hpp"
#include "extension/material_builder.hpp"
#include "extension/mesh_bridge.hpp"
#include "extension/mission_bridge.hpp"
#include "extension/physics_bridge.hpp"
#include "extension/spawn_bridge.hpp"
#include "extension/streaming_bridge.hpp"
#include "extension/terrain_bridge.hpp"
#include "extension/texture_bridge.hpp"
#include "extension/world_assembler.hpp"

#include <gdextension_interface.h>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/defs.hpp>
#include <godot_cpp/godot.hpp>

namespace {

using namespace godot;

void initialize_just_godot_module(ModuleInitializationLevel level) {
    if (level != MODULE_INITIALIZATION_LEVEL_SCENE) {
        return;
    }
    ClassDB::register_class<JCProbe>();
    ClassDB::register_class<JCActorBridge>();
    ClassDB::register_class<JCCharacterBridge>();
    ClassDB::register_class<JCGameBridge>();
    ClassDB::register_class<JCGameContent>();
    ClassDB::register_class<JCHudArt>();
    ClassDB::register_class<JCFrontendArt>();
    ClassDB::register_class<JCMaterialBuilder>();
    ClassDB::register_class<JCMeshBridge>();
    ClassDB::register_class<JCMissionBridge>();
    ClassDB::register_class<JCPhysicsBridge>();
    ClassDB::register_class<JCSpawnBridge>();
    ClassDB::register_class<JCStreamingBridge>();
    ClassDB::register_class<JCTerrainBridge>();
    ClassDB::register_class<JCTextureBridge>();
    ClassDB::register_class<JCWorldAssembler>();
    ClassDB::register_class<JCBehaviourGraph>();
    ClassDB::register_class<JCNavGraph>();
}

void uninitialize_just_godot_module(ModuleInitializationLevel level) {
    if (level != MODULE_INITIALIZATION_LEVEL_SCENE) {
        return;
    }
}

} // namespace

extern "C" {

// GDExtension entry point named by godot/just_godot.gdextension. Registers
// JCProbe, JCActorBridge, JCCharacterBridge, JCGameBridge, JCGameContent, JCHudArt,
// JCFrontendArt,
// JCMaterialBuilder, JCMeshBridge, JCMissionBridge, JCPhysicsBridge,
// JCSpawnBridge, JCStreamingBridge, JCTerrainBridge, JCTextureBridge and
// JCWorldAssembler with the scene-level ClassDB and reports initialization
// success.
GDE_EXPORT GDExtensionBool just_godot_library_init(
    GDExtensionInterfaceGetProcAddress p_get_proc_address, GDExtensionClassLibraryPtr p_library,
    GDExtensionInitialization *r_initialization) {
    godot::GDExtensionBinding::InitObject init_object(p_get_proc_address, p_library,
                                                      r_initialization);
    init_object.register_initializer(initialize_just_godot_module);
    init_object.register_terminator(uninitialize_just_godot_module);
    init_object.set_minimum_library_initialization_level(MODULE_INITIALIZATION_LEVEL_SCENE);
    return init_object.init();
}

} // extern "C"
