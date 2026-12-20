#include "extension/ai_bridge.hpp"

#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <bit>
#include <cstring>

namespace godot {

namespace {

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

// u64 hash -> int64 Variant without changing the bit pattern.
int64_t hash_to_variant(std::uint64_t hash) {
    return std::bit_cast<int64_t>(hash);
}

PackedInt32Array packed_indices(const std::vector<std::uint32_t> &values) {
    PackedInt32Array array;
    array.resize(static_cast<int64_t>(values.size()));
    for (std::size_t i = 0; i < values.size(); ++i) {
        // kJcFsmNoIndex (0xffffffff) crosses as -1; every other value is a
        // plain index.
        array[static_cast<int32_t>(i)] = static_cast<int32_t>(values[i]);
    }
    return array;
}

Dictionary bindings_to_dictionary(const std::map<std::string, std::string> &bindings) {
    Dictionary dictionary;
    for (const auto &[name, value] : bindings) {
        dictionary[String(name.c_str())] = String(value.c_str());
    }
    return dictionary;
}

} // namespace

// --- JCBehaviourGraph -------------------------------------------------------

void JCBehaviourGraph::_bind_methods() {
    ClassDB::bind_method(D_METHOD("set_source_name", "value"), &JCBehaviourGraph::set_source_name);
    ClassDB::bind_method(D_METHOD("get_source_name"), &JCBehaviourGraph::get_source_name);
    ClassDB::bind_method(D_METHOD("set_kind", "value"), &JCBehaviourGraph::set_kind);
    ClassDB::bind_method(D_METHOD("get_kind"), &JCBehaviourGraph::get_kind);
    ClassDB::bind_method(D_METHOD("set_variables", "value"), &JCBehaviourGraph::set_variables);
    ClassDB::bind_method(D_METHOD("get_variables"), &JCBehaviourGraph::get_variables);
    ClassDB::bind_method(D_METHOD("set_inputs", "value"), &JCBehaviourGraph::set_inputs);
    ClassDB::bind_method(D_METHOD("get_inputs"), &JCBehaviourGraph::get_inputs);
    ClassDB::bind_method(D_METHOD("set_states", "value"), &JCBehaviourGraph::set_states);
    ClassDB::bind_method(D_METHOD("get_states"), &JCBehaviourGraph::get_states);
    ClassDB::bind_method(D_METHOD("set_transitions", "value"), &JCBehaviourGraph::set_transitions);
    ClassDB::bind_method(D_METHOD("get_transitions"), &JCBehaviourGraph::get_transitions);
    ClassDB::bind_method(D_METHOD("set_state_names", "value"), &JCBehaviourGraph::set_state_names);
    ClassDB::bind_method(D_METHOD("get_state_names"), &JCBehaviourGraph::get_state_names);
    ClassDB::bind_method(D_METHOD("set_input_names", "value"), &JCBehaviourGraph::set_input_names);
    ClassDB::bind_method(D_METHOD("get_input_names"), &JCBehaviourGraph::get_input_names);
    ClassDB::bind_method(D_METHOD("set_start_state", "value"), &JCBehaviourGraph::set_start_state);
    ClassDB::bind_method(D_METHOD("get_start_state"), &JCBehaviourGraph::get_start_state);
    ClassDB::bind_method(D_METHOD("set_done_state", "value"), &JCBehaviourGraph::set_done_state);
    ClassDB::bind_method(D_METHOD("get_done_state"), &JCBehaviourGraph::get_done_state);
    ClassDB::bind_method(D_METHOD("set_failed_state", "value"),
                         &JCBehaviourGraph::set_failed_state);
    ClassDB::bind_method(D_METHOD("get_failed_state"), &JCBehaviourGraph::get_failed_state);
    ClassDB::bind_method(D_METHOD("set_unresolved", "value"), &JCBehaviourGraph::set_unresolved);
    ClassDB::bind_method(D_METHOD("get_unresolved"), &JCBehaviourGraph::get_unresolved);
    ClassDB::bind_method(D_METHOD("set_canonical_hash", "value"),
                         &JCBehaviourGraph::set_canonical_hash);
    ClassDB::bind_method(D_METHOD("get_canonical_hash"), &JCBehaviourGraph::get_canonical_hash);
    ClassDB::bind_method(D_METHOD("set_version", "value"), &JCBehaviourGraph::set_version);
    ClassDB::bind_method(D_METHOD("get_version"), &JCBehaviourGraph::get_version);
    ClassDB::bind_method(D_METHOD("set_transition_graph_resolved", "value"),
                         &JCBehaviourGraph::set_transition_graph_resolved);
    ClassDB::bind_method(D_METHOD("get_transition_graph_resolved"),
                         &JCBehaviourGraph::get_transition_graph_resolved);
    ClassDB::bind_method(D_METHOD("set_action_strings", "value"),
                         &JCBehaviourGraph::set_action_strings);
    ClassDB::bind_method(D_METHOD("get_action_strings"), &JCBehaviourGraph::get_action_strings);
    ClassDB::bind_method(D_METHOD("set_alignment", "value"), &JCBehaviourGraph::set_alignment);
    ClassDB::bind_method(D_METHOD("get_alignment"), &JCBehaviourGraph::get_alignment);
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "source_name"), "set_source_name",
                 "get_source_name");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "kind"), "set_kind", "get_kind");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "variables", PROPERTY_HINT_ARRAY_TYPE, "Dictionary"),
                 "set_variables", "get_variables");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "inputs", PROPERTY_HINT_ARRAY_TYPE, "Dictionary"),
                 "set_inputs", "get_inputs");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "states", PROPERTY_HINT_ARRAY_TYPE, "Dictionary"),
                 "set_states", "get_states");
    ADD_PROPERTY(
        PropertyInfo(Variant::ARRAY, "transitions", PROPERTY_HINT_ARRAY_TYPE, "Dictionary"),
        "set_transitions", "get_transitions");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_STRING_ARRAY, "state_names"), "set_state_names",
                 "get_state_names");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_STRING_ARRAY, "input_names"), "set_input_names",
                 "get_input_names");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "start_state"), "set_start_state",
                 "get_start_state");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "done_state"), "set_done_state", "get_done_state");
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "failed_state"), "set_failed_state",
                 "get_failed_state");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_STRING_ARRAY, "unresolved"), "set_unresolved",
                 "get_unresolved");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "canonical_hash"), "set_canonical_hash",
                 "get_canonical_hash");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "version"), "set_version", "get_version");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "transition_graph_resolved"),
                 "set_transition_graph_resolved", "get_transition_graph_resolved");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_STRING_ARRAY, "action_strings"), "set_action_strings",
                 "get_action_strings");
    ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "alignment"), "set_alignment", "get_alignment");
}

void JCNavGraph::_bind_methods() {
    BIND_CONSTANT(NODE_FLAG_CROUCH);
    BIND_CONSTANT(NODE_FLAG_ROAD);
    BIND_CONSTANT(NODE_FLAG_ENTER);
    ClassDB::bind_method(D_METHOD("set_source_name", "value"), &JCNavGraph::set_source_name);
    ClassDB::bind_method(D_METHOD("get_source_name"), &JCNavGraph::get_source_name);
    ClassDB::bind_method(D_METHOD("set_node_positions", "value"), &JCNavGraph::set_node_positions);
    ClassDB::bind_method(D_METHOD("get_node_positions"), &JCNavGraph::get_node_positions);
    ClassDB::bind_method(D_METHOD("set_node_hide", "value"), &JCNavGraph::set_node_hide);
    ClassDB::bind_method(D_METHOD("get_node_hide"), &JCNavGraph::get_node_hide);
    ClassDB::bind_method(D_METHOD("set_node_flags", "value"), &JCNavGraph::set_node_flags);
    ClassDB::bind_method(D_METHOD("get_node_flags"), &JCNavGraph::get_node_flags);
    ClassDB::bind_method(D_METHOD("set_edge_begin", "value"), &JCNavGraph::set_edge_begin);
    ClassDB::bind_method(D_METHOD("get_edge_begin"), &JCNavGraph::get_edge_begin);
    ClassDB::bind_method(D_METHOD("set_edge_count", "value"), &JCNavGraph::set_edge_count);
    ClassDB::bind_method(D_METHOD("get_edge_count"), &JCNavGraph::get_edge_count);
    ClassDB::bind_method(D_METHOD("set_edges", "value"), &JCNavGraph::set_edges);
    ClassDB::bind_method(D_METHOD("get_edges"), &JCNavGraph::get_edges);
    ClassDB::bind_method(D_METHOD("set_hull", "value"), &JCNavGraph::set_hull);
    ClassDB::bind_method(D_METHOD("get_hull"), &JCNavGraph::get_hull);
    ClassDB::bind_method(D_METHOD("set_bbox_min", "value"), &JCNavGraph::set_bbox_min);
    ClassDB::bind_method(D_METHOD("get_bbox_min"), &JCNavGraph::get_bbox_min);
    ClassDB::bind_method(D_METHOD("set_bbox_max", "value"), &JCNavGraph::set_bbox_max);
    ClassDB::bind_method(D_METHOD("get_bbox_max"), &JCNavGraph::get_bbox_max);
    ClassDB::bind_method(D_METHOD("set_kdtree_hash", "value"), &JCNavGraph::set_kdtree_hash);
    ClassDB::bind_method(D_METHOD("get_kdtree_hash"), &JCNavGraph::get_kdtree_hash);
    ClassDB::bind_method(D_METHOD("set_kdtree_bytes", "value"), &JCNavGraph::set_kdtree_bytes);
    ClassDB::bind_method(D_METHOD("get_kdtree_bytes"), &JCNavGraph::get_kdtree_bytes);
    ClassDB::bind_method(D_METHOD("set_canonical_hash", "value"), &JCNavGraph::set_canonical_hash);
    ClassDB::bind_method(D_METHOD("get_canonical_hash"), &JCNavGraph::get_canonical_hash);
    ADD_PROPERTY(PropertyInfo(Variant::STRING, "source_name"), "set_source_name",
                 "get_source_name");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_VECTOR3_ARRAY, "node_positions"),
                 "set_node_positions", "get_node_positions");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_BYTE_ARRAY, "node_hide"), "set_node_hide",
                 "get_node_hide");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "node_flags"), "set_node_flags",
                 "get_node_flags");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "edge_begin"), "set_edge_begin",
                 "get_edge_begin");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "edge_count"), "set_edge_count",
                 "get_edge_count");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "edges"), "set_edges", "get_edges");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_INT32_ARRAY, "hull"), "set_hull", "get_hull");
    ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "bbox_min"), "set_bbox_min", "get_bbox_min");
    ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "bbox_max"), "set_bbox_max", "get_bbox_max");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "kdtree_hash"), "set_kdtree_hash", "get_kdtree_hash");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "kdtree_bytes"), "set_kdtree_bytes",
                 "get_kdtree_bytes");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "canonical_hash"), "set_canonical_hash",
                 "get_canonical_hash");
    ClassDB::bind_method(D_METHOD("node_count"), &JCNavGraph::node_count);
    ClassDB::bind_method(D_METHOD("edge_count"), &JCNavGraph::edge_count);
    ClassDB::bind_method(D_METHOD("to_astar3d"), &JCNavGraph::to_astar3d);
}

Ref<AStar3D> JCNavGraph::to_astar3d() const {
    Ref<AStar3D> astar;
    astar.instantiate();
    const int64_t count = node_positions_.size();
    for (int64_t i = 0; i < count; ++i) {
        astar->add_point(i, node_positions_[i]);
    }
    for (int64_t i = 0; i < count; ++i) {
        if (i >= edge_begin_.size() || i >= edge_count_.size()) {
            break;
        }
        const int64_t begin = edge_begin_[i];
        const int64_t length = edge_count_[i];
        for (int64_t e = begin; e < begin + length && e < edges_.size(); ++e) {
            const int64_t destination = edges_[e];
            // AStar3D rejects self edges and keeps one connection per pair;
            // the decoded duplicate/self edges stay in the Resource arrays.
            if (destination < 0 || destination >= count || destination == i) {
                continue;
            }
            if (astar->are_points_connected(i, destination, false)) {
                continue;
            }
            astar->connect_points(i, destination, false);
        }
    }
    return astar;
}

// --- conversions ------------------------------------------------------------

Ref<JCBehaviourGraph> jc_behaviour_graph_from_fsm(const just_godot::JcFsmGraph &graph) {
    Ref<JCBehaviourGraph> resource;
    resource.instantiate();
    resource->set_source_name(string_from_view(graph.source_name));
    resource->set_kind("authored");

    Array variables;
    for (const just_godot::JcFsmVariable &variable : graph.variables) {
        Dictionary entry;
        entry["name"] = String(variable.name.c_str());
        entry["type"] = String(variable.type.c_str());
        entry["value"] = String(variable.value.c_str());
        variables.push_back(entry);
    }
    resource->set_variables(variables);

    Array inputs;
    for (const just_godot::JcFsmInput &input : graph.inputs) {
        Dictionary entry;
        entry["name"] = String(input.name.c_str());
        entry["class"] = String(input.class_name.c_str());
        entry["negated"] = input.negated;
        entry["invars"] = bindings_to_dictionary(input.invars);
        entry["outvars"] = bindings_to_dictionary(input.outvars);
        inputs.push_back(entry);
    }
    resource->set_inputs(inputs);

    Array states;
    PackedStringArray state_names;
    for (const just_godot::JcFsmState &state : graph.states) {
        Dictionary entry;
        entry["name"] = String(state.name.c_str());
        entry["action"] = String(state.action.c_str());
        entry["action_stem"] =
            just_godot::JcFsmGraph::action_is_stem(state.action)
                ? String(just_godot::JcFsmGraph::action_stem(state.action).c_str())
                : String();
        entry["invars"] = bindings_to_dictionary(state.invars);
        entry["outvars"] = bindings_to_dictionary(state.outvars);
        states.push_back(entry);
        state_names.append(String(state.name.c_str()));
    }
    resource->set_states(states);
    resource->set_state_names(state_names);

    Array transitions;
    for (const just_godot::JcFsmTransition &transition : graph.transitions) {
        Dictionary entry;
        entry["name"] = String(transition.name.c_str());
        entry["target"] = String(transition.target.c_str());
        entry["target_index"] = static_cast<int64_t>(transition.target_index);
        PackedStringArray input_names;
        for (const std::string &name : transition.inputs) {
            input_names.append(String(name.c_str()));
        }
        PackedStringArray source_names;
        for (const std::string &name : transition.sources) {
            source_names.append(String(name.c_str()));
        }
        entry["inputs"] = input_names;
        entry["sources"] = source_names;
        entry["input_indices"] = packed_indices(transition.input_indices);
        entry["source_indices"] = packed_indices(transition.source_indices);
        transitions.push_back(entry);
    }
    resource->set_transitions(transitions);

    PackedStringArray input_names;
    for (const just_godot::JcFsmInput &input : graph.inputs) {
        input_names.append(String(input.name.c_str()));
    }
    resource->set_input_names(input_names);
    resource->set_start_state(String(graph.start_state.c_str()));
    resource->set_done_state(String(graph.done_state.c_str()));
    resource->set_failed_state(String(graph.failed_state.c_str()));
    PackedStringArray unresolved;
    for (const std::string &line : graph.unresolved) {
        unresolved.append(String(line.c_str()));
    }
    resource->set_unresolved(unresolved);
    resource->set_canonical_hash(hash_to_variant(graph.canonical_hash()));
    return resource;
}

Ref<JCBehaviourGraph> jc_behaviour_graph_from_cooked(const just_godot::JcCookedBehaviour &cooked,
                                                     const just_godot::JcCookedAlignment &alignment,
                                                     bool has_alignment) {
    Ref<JCBehaviourGraph> resource;
    resource.instantiate();
    resource->set_source_name(string_from_view(cooked.source_name));
    resource->set_kind("cooked");
    resource->set_version(static_cast<int64_t>(cooked.version));
    resource->set_transition_graph_resolved(cooked.transition_graph_resolved);

    Array states;
    for (std::size_t i = 0; i < cooked.states.size(); ++i) {
        const just_godot::JcCookedStateRecord &state = cooked.states[i];
        Dictionary entry;
        entry["action_index"] = static_cast<int64_t>(state.action_index);
        const char *action = cooked.action_string_for_state(static_cast<std::uint32_t>(i));
        entry["action_string"] = action != nullptr ? String(action) : String();
        entry["group_index"] = static_cast<int64_t>(state.group_index);
        entry["source_list_index"] = static_cast<int64_t>(state.source_list_index);
        String authored_state;
        if (has_alignment && i < alignment.state_names.size()) {
            authored_state = String(alignment.state_names[i].c_str());
        }
        entry["authored_state"] = authored_state;
        states.push_back(entry);
    }
    resource->set_states(states);

    Array inputs;
    for (const just_godot::JcCookedInputRecord &input : cooked.inputs) {
        Dictionary entry;
        entry["class_tag"] = static_cast<int64_t>(input.class_tag);
        entry["slot"] = static_cast<int64_t>(input.field_a);
        entry["group"] = static_cast<int64_t>(input.field_b);
        inputs.push_back(entry);
    }
    resource->set_inputs(inputs);

    Array transitions;
    for (const just_godot::JcCookedTransition &transition : cooked.transitions) {
        Dictionary entry;
        entry["id"] = static_cast<int64_t>(transition.id);
        entry["target_state"] = static_cast<int64_t>(transition.target_state);
        entry["flag"] = static_cast<int64_t>(transition.flag);
        entry["inputs"] = packed_indices(transition.inputs);
        entry["sources"] = packed_indices(transition.sources);
        transitions.push_back(entry);
    }
    resource->set_transitions(transitions);

    Array variables;
    for (const just_godot::JcCookedVariable &variable : cooked.variables) {
        Dictionary entry;
        entry["name"] = String(variable.name.c_str());
        entry["type"] = String(variable.type.c_str());
        entry["type_id"] = static_cast<int64_t>(variable.type_id);
        entry["value"] = String(variable.value.c_str());
        entry["is_text"] = variable.is_text;
        entry["is_number"] = variable.is_number;
        entry["number"] = variable.number;
        variables.push_back(entry);
    }
    resource->set_variables(variables);

    PackedStringArray action_strings;
    for (const std::string &text : cooked.action_strings) {
        action_strings.append(String(text.c_str()));
    }
    resource->set_action_strings(action_strings);

    Dictionary alignment_report;
    alignment_report["available"] = has_alignment;
    alignment_report["validated"] = has_alignment && alignment.validated;
    alignment_report["exact"] = has_alignment && alignment.exact;
    alignment_report["solutions"] = has_alignment ? alignment.solutions : 0;
    alignment_report["dropped_input"] = String(alignment.dropped_input.c_str());
    alignment_report["dropped_transition"] = String(alignment.dropped_transition.c_str());
    alignment_report["dropped_source"] = String(alignment.dropped_source.c_str());
    alignment_report["error"] = String(alignment.error.c_str());
    PackedStringArray aligned_states;
    for (const std::string &name : alignment.state_names) {
        aligned_states.append(String(name.c_str()));
    }
    alignment_report["state_names"] = aligned_states;
    PackedStringArray aligned_inputs;
    for (const std::string &name : alignment.input_names) {
        aligned_inputs.append(String(name.c_str()));
    }
    alignment_report["input_names"] = aligned_inputs;
    alignment_report["canonical_hash"] =
        has_alignment ? hash_to_variant(alignment.canonical_hash()) : int64_t(0);
    resource->set_alignment(alignment_report);

    resource->set_canonical_hash(hash_to_variant(cooked.canonical_hash()));
    return resource;
}

Ref<JCNavGraph> jc_nav_graph_from_ai_graph(const just_godot::JcAiGraph &graph) {
    Ref<JCNavGraph> resource;
    resource.instantiate();
    resource->set_source_name(string_from_view(graph.source_name));

    PackedVector3Array positions;
    positions.resize(static_cast<int64_t>(graph.nodes.size()));
    PackedByteArray hide;
    hide.resize(static_cast<int64_t>(graph.nodes.size()));
    PackedInt32Array flags;
    flags.resize(static_cast<int64_t>(graph.nodes.size()));
    PackedInt32Array edge_begin;
    edge_begin.resize(static_cast<int64_t>(graph.nodes.size()));
    PackedInt32Array edge_count;
    edge_count.resize(static_cast<int64_t>(graph.nodes.size()));
    for (std::size_t i = 0; i < graph.nodes.size(); ++i) {
        const just_godot::JcAiGraphNode &node = graph.nodes[i];
        positions[static_cast<int64_t>(i)] =
            Vector3(node.position.x, node.position.y, node.position.z);
        hide[static_cast<int64_t>(i)] = static_cast<int32_t>(node.hide);
        int32_t value = 0;
        if (node.crouch) {
            value |= JCNavGraph::NODE_FLAG_CROUCH;
        }
        if (node.road) {
            value |= JCNavGraph::NODE_FLAG_ROAD;
        }
        if (node.enter) {
            value |= JCNavGraph::NODE_FLAG_ENTER;
        }
        flags[static_cast<int64_t>(i)] = value;
        edge_begin[static_cast<int64_t>(i)] = static_cast<int32_t>(node.edge_begin);
        edge_count[static_cast<int64_t>(i)] = static_cast<int32_t>(node.edge_count);
    }
    resource->set_node_positions(positions);
    resource->set_node_hide(hide);
    resource->set_node_flags(flags);
    resource->set_edge_begin(edge_begin);
    resource->set_edge_count(edge_count);

    PackedInt32Array edges;
    edges.resize(static_cast<int64_t>(graph.edges.size()));
    for (std::size_t i = 0; i < graph.edges.size(); ++i) {
        edges[static_cast<int64_t>(i)] = static_cast<int32_t>(graph.edges[i]);
    }
    resource->set_edges(edges);

    PackedInt32Array hull;
    hull.resize(static_cast<int64_t>(graph.hull.size()));
    for (std::size_t i = 0; i < graph.hull.size(); ++i) {
        hull[static_cast<int64_t>(i)] = static_cast<int32_t>(graph.hull[i]);
    }
    resource->set_hull(hull);

    resource->set_bbox_min(Vector3(graph.bbox_min.x, graph.bbox_min.y, graph.bbox_min.z));
    resource->set_bbox_max(Vector3(graph.bbox_max.x, graph.bbox_max.y, graph.bbox_max.z));
    resource->set_kdtree_hash(hash_to_variant(graph.kdtree_hash()));
    resource->set_kdtree_bytes(
        static_cast<int64_t>(graph.kdtree_type.size() + graph.kdtree_split.size()));
    resource->set_canonical_hash(hash_to_variant(graph.canonical_hash()));
    return resource;
}

} // namespace godot
