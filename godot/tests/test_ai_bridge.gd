extends "res://tests/test_case.gd"

## W6.4 AI content bridge tests (docs/playability-plan.md W6.4): the
## JCBehaviourGraph Resource shape decoded from a synthetic authored `.fsm`,
## the JCNavGraph Resource and its AStar3D conversion from a synthetic `.spg`,
## and the JCGameContent resolve path (self-skips when no installation is
## available). Synthetic bytes only; no corpus, no wall clock.
##
## The suite needs the native extension (ClassDB classes JCGameBridge,
## JCBehaviourGraph, JCNavGraph). Without it every test returns early.

const BRIDGE_CLASS := "JCGameBridge"


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists(BRIDGE_CLASS):
		return null
	return ClassDB.instantiate(BRIDGE_CLASS) as RefCounted


func _u8(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)


func _u16(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)
	bytes.append((value >> 8) & 0xFF)


func _u32(bytes: PackedByteArray, value: int) -> void:
	bytes.append(value & 0xFF)
	bytes.append((value >> 8) & 0xFF)
	bytes.append((value >> 16) & 0xFF)
	bytes.append((value >> 24) & 0xFF)


func _f32(bytes: PackedByteArray, value: float) -> void:
	bytes.append_array(PackedFloat32Array([value]).to_byte_array())


func _name(bytes: PackedByteArray, text: String) -> void:
	var ascii := text.to_ascii_buffer()
	_u32(bytes, ascii.size())
	bytes.append_array(ascii)


func _variant_string(text: String) -> PackedByteArray:
	var bytes := PackedByteArray()
	_u8(bytes, 3) # Raw Property variant type 3: u16 length + bytes
	_u16(bytes, text.length())
	bytes.append_array(text.to_ascii_buffer())
	return bytes


func _variant_i32(value: int) -> PackedByteArray:
	var bytes := PackedByteArray()
	_u8(bytes, 1) # Raw Property variant type 1: i32
	_u32(bytes, value)
	return bytes


func _named_variant(name: String, variant: PackedByteArray) -> PackedByteArray:
	var bytes := PackedByteArray()
	_name(bytes, name)
	bytes.append_array(variant)
	return bytes


func _named_child(name: String, node: PackedByteArray) -> PackedByteArray:
	var bytes := PackedByteArray()
	_name(bytes, name)
	bytes.append_array(node)
	return bytes


func _section(type: int, elements: Array) -> PackedByteArray:
	var bytes := PackedByteArray()
	_u16(bytes, type)
	_u16(bytes, elements.size())
	for element in elements:
		bytes.append_array(element)
	return bytes


func _node(sections: Array) -> PackedByteArray:
	var bytes := PackedByteArray()
	_u8(bytes, sections.size())
	for section in sections:
		bytes.append_array(section)
	return bytes


## A minimal authored behaviour graph: two states, one input, one transition.
func _synthetic_fsm() -> PackedByteArray:
	var variables := _node([_section(1, [
		_named_child("health", _node([
			_section(2, [
				_named_variant("_type", _variant_string("float")),
				_named_variant("_value", _variant_string("100")),
			]),
		])),
	])])
	var inputs := _node([_section(1, [
		_named_child("see_enemy", _node([
			_section(2, [
				_named_variant("_class", _variant_string("CVisionInput")),
				_named_variant("_neg", _variant_i32(1)),
			]),
		])),
	])])
	var states := _node([_section(1, [
		_named_child("idle", _node([
			_section(2, [_named_variant("_action", _variant_string("CTimerInput"))]),
		])),
		_named_child("attack", _node([
			_section(2, [_named_variant("_action", _variant_string("attack.xml"))]),
		])),
	])])
	var transitions := _node([_section(1, [
		_named_child("t0", _node([
			_section(2, [_named_variant("_target", _variant_string("attack"))]),
			_section(1, [
				_named_child("_inputs", _node([
					_section(2, [_named_variant("see_enemy", _variant_string(""))]),
				])),
				_named_child("_sources", _node([
					_section(2, [_named_variant("idle", _variant_string(""))]),
				])),
			]),
		])),
	])])
	var fsm := _node([
		_section(1, [
			_named_child("_variables", variables),
			_named_child("_inputs", inputs),
			_named_child("_states", states),
			_named_child("_transitions", transitions),
		]),
		_section(2, [_named_variant("_start_state", _variant_string("idle"))]),
	])
	return _node([_section(1, [_named_child("_fsm", fsm)])])


func _spg_section(name: String, payload: PackedByteArray) -> PackedByteArray:
	var bytes := PackedByteArray()
	var padded := name.to_ascii_buffer()
	for index in range(12):
		bytes.append(padded[index] if index < padded.size() else 0)
	_u32(bytes, payload.size())
	bytes.append_array(payload)
	while bytes.size() % 4 != 0:
		bytes.append(0)
	return bytes


## A minimal navigation graph: 3 nodes, 3 directed edges, flags on node 1/2.
func _synthetic_spg() -> PackedByteArray:
	var bytes := PackedByteArray()
	bytes.append_array("AI-GRAPH-9".to_ascii_buffer())
	bytes.append(0)
	bytes.append(0)
	_u32(bytes, 12) # reserved

	var positions := PackedByteArray()
	for position: Vector3 in [Vector3(0, 0, 0), Vector3(10, 0, 0), Vector3(10, 0, 10)]:
		_f32(positions, position.x)
		_f32(positions, position.y)
		_f32(positions, position.z)
	var aabbox := PackedByteArray()
	for value: float in [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 0.5, 0.25, 0.125]:
		_f32(aabbox, value)
	var enter := PackedByteArray()
	_u16(enter, 2)
	var hull := PackedByteArray()
	for node_index: int in [0, 1, 2]:
		_u16(hull, node_index)
	var edge_index := PackedByteArray()
	for begin: int in [0, 2, 3]:
		_u32(edge_index, begin)
	var kdtree_split := PackedByteArray()
	for value: float in [1.5, 2.5, 3.5]:
		_f32(kdtree_split, value)
	var edge_nodes := PackedByteArray()
	for node_index: int in [1, 2, 0]:
		_u16(edge_nodes, node_index)

	bytes.append_array(_spg_section("AABBOX", aabbox))
	bytes.append_array(_spg_section("NODE POS", positions))
	bytes.append_array(_spg_section("NODE ISHIDE", PackedByteArray([0xFF, 2, 0xFF])))
	bytes.append_array(_spg_section("NODE ISCROUC", PackedByteArray([0, 1, 0])))
	bytes.append_array(_spg_section("NODE ISROAD", PackedByteArray([0, 0, 1])))
	bytes.append_array(_spg_section("NODE ISENTER", enter))
	bytes.append_array(_spg_section("CONVEX HULL", hull))
	bytes.append_array(_spg_section("KDTREE TYPE", PackedByteArray([1, 2, 3])))
	bytes.append_array(_spg_section("KDTREE SPLIT", kdtree_split))
	bytes.append_array(_spg_section("NODE EDGEIND", edge_index))
	bytes.append_array(_spg_section("NODE EDGECNT", PackedByteArray([2, 1, 0])))
	bytes.append_array(_spg_section("EDGE NODEIND", edge_nodes))
	return bytes


func test_behaviour_graph_resource_shape() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var result: Dictionary = bridge.call("decode_fsm", _synthetic_fsm(), "synthetic.fsm")
	expect_eq(result.get("disposition", ""), "ok", "the synthetic FSM decodes")
	var resource: Variant = result.get("resource")
	expect_true(resource != null, "the decode returns a Resource")
	if resource == null:
		return
	expect_true(resource is Resource, "JCBehaviourGraph is a Resource")
	expect_eq(resource.get_class(), "JCBehaviourGraph", "the resource class is JCBehaviourGraph")
	expect_eq(resource.get("kind"), "authored", "an authored graph is labelled authored")
	expect_eq(resource.get("state_names"), PackedStringArray(["idle", "attack"]),
			"state names keep the authored order")
	expect_eq((resource.get("states") as Array).size(), 2, "two states")
	expect_eq((resource.get("inputs") as Array).size(), 1, "one input")
	expect_eq((resource.get("transitions") as Array).size(), 1, "one transition")
	var transition: Dictionary = (resource.get("transitions") as Array)[0]
	expect_eq(transition.get("target_index", -1), 1, "the transition target index resolves")
	expect_eq((transition.get("source_indices") as PackedInt32Array)[0], 0,
			"the transition source index resolves")
	var input: Dictionary = (resource.get("inputs") as Array)[0]
	expect_eq(input.get("class"), "CVisionInput", "the input class is retained")
	expect_eq(input.get("negated"), true, "the negated flag is decoded")
	var variable: Dictionary = (resource.get("variables") as Array)[0]
	expect_eq(variable.get("type"), "float", "the variable type is retained")
	expect_ne(resource.get("canonical_hash"), 0, "the canonical hash is non-zero")
	expect_eq((resource.get("unresolved") as PackedStringArray).size(), 0,
			"the synthetic graph has no dangling references")


func test_behaviour_graph_reports_malformed_bytes() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var broken := PackedByteArray([1, 1, 0, 1, 0])
	var result: Dictionary = bridge.call("decode_fsm", broken, "broken.fsm")
	expect_eq(result.get("disposition", ""), "error", "malformed bytes are an error")
	expect_eq(result.get("resource"), null, "no resource is fabricated")
	expect_eq((result.get("error", {}) as Dictionary).get("code", ""), "malformed",
			"the structured error is malformed")


func test_nav_graph_and_astar_counts() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var result: Dictionary = bridge.call("decode_ai_graph", _synthetic_spg(), "synthetic.spg")
	expect_eq(result.get("disposition", ""), "ok", "the synthetic SPG decodes")
	var nav: Variant = result.get("resource")
	expect_true(nav != null, "the decode returns a Resource")
	if nav == null:
		return
	expect_eq(nav.get_class(), "JCNavGraph", "the nav resource class is JCNavGraph")
	expect_eq(nav.call("node_count"), 3, "three nodes")
	expect_eq(nav.call("edge_count"), 3, "three edges")
	var flags: PackedInt32Array = nav.get("node_flags")
	expect_eq(flags[1] & 1, 1, "node 1 is a crouch node")
	expect_eq(flags[2] & 2, 2, "node 2 is a road node")
	expect_eq(flags[2] & 4, 4, "node 2 is an enter node")
	expect_eq((nav.get("node_hide") as PackedByteArray)[1], 2, "node 1 carries a hide slot")
	expect_eq((nav.get("hull") as PackedInt32Array).size(), 3, "the hull is retained")

	var astar: Variant = nav.call("to_astar3d")
	expect_true(astar is AStar3D, "to_astar3d returns an AStar3D")
	if not (astar is AStar3D):
		return
	var astar3d := astar as AStar3D
	expect_eq(astar3d.get_point_count(), 3, "AStar3D has one point per node")
	var connections := 0
	for point_id: int in astar3d.get_point_ids():
		connections += astar3d.get_point_connections(point_id).size()
	expect_eq(connections, 3, "AStar3D keeps every directed edge")


func test_content_resolve_path() -> void:
	if OS.get_environment("JC_GAME_ROOT").is_empty():
		return # no installation: the corpus path self-skips
	var bridge := _bridge_or_skip()
	if bridge == null:
		return
	var booted: Dictionary = bridge.call("boot", OS.get_environment("JC_GAME_ROOT"))
	expect_eq(booted.get("disposition", ""), "ok", "boot with JC_GAME_ROOT succeeds")
	var fsm: Dictionary = bridge.call("load_fsm", "universal_soldier")
	expect_eq(fsm.get("disposition", ""), "ok", "the shipped universal_soldier graph loads")
	var resource: Variant = fsm.get("resource")
	expect_true(resource != null, "load_fsm returns a JCBehaviourGraph")
	var report: Dictionary = fsm.get("report", {})
	expect_true(int(report.get("states", 0)) > 0, "the report counts the states")
	var bfsm: Dictionary = bridge.call("load_bfsm", "a1m1_beach_boy")
	expect_eq(bfsm.get("disposition", ""), "ok", "the cooked A1M1 beach graph loads")
	var bfsm_report: Dictionary = bfsm.get("report", {})
	expect_true(int(bfsm_report.get("version", 0)) >= 1, "the cooked container version is reported")
	expect_true(int(bfsm_report.get("states", 0)) > 0, "the cooked report counts the states")
	var nav: Dictionary = bridge.call("load_ai_graph", "st_sea_puertoprimobeach")
	expect_eq(nav.get("disposition", ""), "ok", "the beach nav graph loads")
	expect_eq((nav.get("report", {}) as Dictionary).get("nodes", 0), 498, "498 nav nodes")
