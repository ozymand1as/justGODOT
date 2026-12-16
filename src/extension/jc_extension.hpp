#pragma once

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>

namespace godot {

// Thin Godot-facing probe used to verify that the GDExtension loads.
// It carries no engine logic; build metadata is read-only.
class JCProbe : public RefCounted {
    GDCLASS(JCProbe, RefCounted)

protected:
    static void _bind_methods();

public:
    // Returns extension metadata: "name", "version", "godot_cpp_commit",
    // "cxx_standard", "build_type", "compiler" and "provenance_labels".
    // The call cannot fail and never mutates engine state.
    Dictionary get_build_info() const;
};

} // namespace godot
