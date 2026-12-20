#pragma once

#include "assets/ai_graph_reader.hpp"
#include "assets/fsm_reader.hpp"

#include <godot_cpp/classes/a_star3d.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/vector3.hpp>

namespace godot {

// ---------------------------------------------------------------------------
// JCBehaviourGraph: the Godot Resource form of one decoded agent behaviour
// graph (docs/playability-plan.md W6.4). Authored `.fsm` graphs fill
// variables/inputs/states/transitions with the authored names and resolved
// reference indices; cooked `.bfsm` graphs fill the cooked tables (opaque
// class tags, slots, action strings, resolved transition graph) plus the
// cooked/authored alignment. The decoder is pure C++ (assets/fsm_reader); this
// bridge only converts. Provenance: the graph data is decoded, the Resource
// conversion is native.
//
// Arrays hold Dictionaries:
//   variables   {name, type, value}
//   inputs      {name, class, negated, invars, outvars}            (authored)
//               {class_tag, slot, group}                          (cooked)
//   states      {name, action, action_stem, invars, outvars}       (authored)
//               {action_index, action_string, group_index,
//                source_list_index, authored_state}               (cooked)
//   transitions {name, target, target_index, inputs, sources,
//                input_indices, source_indices}                    (authored)
//               {id, target_state, flag, inputs, sources}          (cooked)
//
// u64 hashes cross the Variant boundary as int64 bit patterns.
// ---------------------------------------------------------------------------
class JCBehaviourGraph : public Resource {
    GDCLASS(JCBehaviourGraph, Resource)

protected:
    static void _bind_methods();

public:
    JCBehaviourGraph() = default;

    void set_source_name(const String &value) { source_name_ = value; }
    String get_source_name() const { return source_name_; }
    void set_kind(const String &value) { kind_ = value; }
    String get_kind() const { return kind_; }
    void set_variables(const Array &value) { variables_ = value; }
    Array get_variables() const { return variables_; }
    void set_inputs(const Array &value) { inputs_ = value; }
    Array get_inputs() const { return inputs_; }
    void set_states(const Array &value) { states_ = value; }
    Array get_states() const { return states_; }
    void set_transitions(const Array &value) { transitions_ = value; }
    Array get_transitions() const { return transitions_; }
    void set_state_names(const PackedStringArray &value) { state_names_ = value; }
    PackedStringArray get_state_names() const { return state_names_; }
    void set_input_names(const PackedStringArray &value) { input_names_ = value; }
    PackedStringArray get_input_names() const { return input_names_; }
    void set_start_state(const String &value) { start_state_ = value; }
    String get_start_state() const { return start_state_; }
    void set_done_state(const String &value) { done_state_ = value; }
    String get_done_state() const { return done_state_; }
    void set_failed_state(const String &value) { failed_state_ = value; }
    String get_failed_state() const { return failed_state_; }
    void set_unresolved(const PackedStringArray &value) { unresolved_ = value; }
    PackedStringArray get_unresolved() const { return unresolved_; }
    void set_canonical_hash(int64_t value) { canonical_hash_ = value; }
    int64_t get_canonical_hash() const { return canonical_hash_; }
    void set_version(int64_t value) { version_ = value; }
    int64_t get_version() const { return version_; }
    void set_transition_graph_resolved(bool value) { transition_graph_resolved_ = value; }
    bool get_transition_graph_resolved() const { return transition_graph_resolved_; }
    void set_action_strings(const PackedStringArray &value) { action_strings_ = value; }
    PackedStringArray get_action_strings() const { return action_strings_; }
    void set_alignment(const Dictionary &value) { alignment_ = value; }
    Dictionary get_alignment() const { return alignment_; }

private:
    String source_name_;
    String kind_;
    Array variables_;
    Array inputs_;
    Array states_;
    Array transitions_;
    PackedStringArray state_names_;
    PackedStringArray input_names_;
    String start_state_;
    String done_state_;
    String failed_state_;
    PackedStringArray unresolved_;
    int64_t canonical_hash_ = 0;
    int64_t version_ = 0;
    bool transition_graph_resolved_ = false;
    PackedStringArray action_strings_;
    Dictionary alignment_;
};

// ---------------------------------------------------------------------------
// JCNavGraph: the Godot Resource form of one decoded `.spg` AI navigation
// graph (docs/playability-plan.md W6.4). Nodes keep the decoded position,
// hide slot, enter/crouch/road flags and outgoing edge range; edges are the
// flattened directed destination indices; the convex hull, bbox and the
// opaque kdtree payload hash are retained. to_astar3d() materializes the same
// graph as a Godot AStar3D (directed connections) for pathfinding.
//
// node_flags bit values (bound as class constants): NODE_FLAG_CROUCH = 1,
// NODE_FLAG_ROAD = 2, NODE_FLAG_ENTER = 4. node_hide is the raw hide slot
// (0xff = no hide).
// ---------------------------------------------------------------------------
class JCNavGraph : public Resource {
    GDCLASS(JCNavGraph, Resource)

protected:
    static void _bind_methods();

public:
    enum NodeFlag : int32_t {
        NODE_FLAG_CROUCH = 1,
        NODE_FLAG_ROAD = 2,
        NODE_FLAG_ENTER = 4,
    };

    JCNavGraph() = default;

    void set_source_name(const String &value) { source_name_ = value; }
    String get_source_name() const { return source_name_; }
    void set_node_positions(const PackedVector3Array &value) { node_positions_ = value; }
    PackedVector3Array get_node_positions() const { return node_positions_; }
    void set_node_hide(const PackedByteArray &value) { node_hide_ = value; }
    PackedByteArray get_node_hide() const { return node_hide_; }
    void set_node_flags(const PackedInt32Array &value) { node_flags_ = value; }
    PackedInt32Array get_node_flags() const { return node_flags_; }
    void set_edge_begin(const PackedInt32Array &value) { edge_begin_ = value; }
    PackedInt32Array get_edge_begin() const { return edge_begin_; }
    void set_edge_count(const PackedInt32Array &value) { edge_count_ = value; }
    PackedInt32Array get_edge_count() const { return edge_count_; }
    void set_edges(const PackedInt32Array &value) { edges_ = value; }
    PackedInt32Array get_edges() const { return edges_; }
    void set_hull(const PackedInt32Array &value) { hull_ = value; }
    PackedInt32Array get_hull() const { return hull_; }
    void set_bbox_min(const Vector3 &value) { bbox_min_ = value; }
    Vector3 get_bbox_min() const { return bbox_min_; }
    void set_bbox_max(const Vector3 &value) { bbox_max_ = value; }
    Vector3 get_bbox_max() const { return bbox_max_; }
    void set_kdtree_hash(int64_t value) { kdtree_hash_ = value; }
    int64_t get_kdtree_hash() const { return kdtree_hash_; }
    void set_kdtree_bytes(int64_t value) { kdtree_bytes_ = value; }
    int64_t get_kdtree_bytes() const { return kdtree_bytes_; }
    void set_canonical_hash(int64_t value) { canonical_hash_ = value; }
    int64_t get_canonical_hash() const { return canonical_hash_; }

    int64_t node_count() const { return node_positions_.size(); }
    int64_t edge_count() const { return edges_.size(); }

    // Materializes the graph as an AStar3D: one point per node (id = node
    // index, position = decoded position) and one directed connection per
    // edge. Self edges and duplicate connections are skipped (AStar3D
    // rejects them); the caller's report counts them.
    Ref<AStar3D> to_astar3d() const;

private:
    String source_name_;
    PackedVector3Array node_positions_;
    PackedByteArray node_hide_;
    PackedInt32Array node_flags_;
    PackedInt32Array edge_begin_;
    PackedInt32Array edge_count_;
    PackedInt32Array edges_;
    PackedInt32Array hull_;
    Vector3 bbox_min_;
    Vector3 bbox_max_;
    int64_t kdtree_hash_ = 0;
    int64_t kdtree_bytes_ = 0;
    int64_t canonical_hash_ = 0;
};

// --- conversions (native: Godot Resource assembly over the decoded data) ----

Ref<JCBehaviourGraph> jc_behaviour_graph_from_fsm(const just_godot::JcFsmGraph &graph);

Ref<JCBehaviourGraph> jc_behaviour_graph_from_cooked(const just_godot::JcCookedBehaviour &cooked,
                                                     const just_godot::JcCookedAlignment &alignment,
                                                     bool has_alignment);

Ref<JCNavGraph> jc_nav_graph_from_ai_graph(const just_godot::JcAiGraph &graph);

} // namespace godot
