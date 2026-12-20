extends "res://tests/test_case.gd"

## W7.3 physics bridge vehicle tests (docs/playability-plan.md W7.3): the
## Godot-facing drive API through a headless JCPhysicsBridge session.
##
## The suite needs the native extension (the JCPhysicsBridge class). Without
## it every test returns early (the documented skip); the pure RPM/clutch
## model is C++-only and is covered by the C++ vehicle tests.
##
## Synthetic scene only: a static ground box, a four-wheel chassis and the
## decoded section 7.12 Sheldon powertrain values as placeholder curves. No
## corpus, no wall clock.

const BRIDGE_CLASS := "JCPhysicsBridge"


func _bridge_or_skip() -> RefCounted:
	if not ClassDB.class_exists(BRIDGE_CLASS):
		return null
	return ClassDB.instantiate(BRIDGE_CLASS) as RefCounted


func _ground_desc() -> Dictionary:
	return {
		"shape": "box",
		"motion": "static",
		"box_half_extents": [64.0, 0.5, 64.0],
		"position": [0.0, -0.5, 0.0],
		"friction": 0.8,
	}


func _wheel(position: Array, steerable: bool, driven: bool) -> Dictionary:
	return {
		"position": position,
		"radius": 0.51,
		"width": 0.4,
		"suspension_min_length": 0.04,
		"suspension_max_length": 0.5,
		"suspension_strength_kn_per_m": 30.0,
		"suspension_damping_kn_s_per_m": 9.0,
		"steerable": steerable,
		"driven": driven,
		"handbrake": driven,
		"brake_torque": 1500.0,
		"handbrake_torque": 1500.0,
		"max_steer_angle": 0.6,
		"tire_friction": 0.55,
		"wheel_mass": 20.0,
	}


func _engine_desc() -> Dictionary:
	return {
		"peak_torque": 700.0,
		"torque_at_min": 0.5,
		"torque_at_max": 0.5,
		"resistance_at_min": 0.25,
		"resistance_at_opt": 0.35,
		"resistance_at_max": 1.0,
		"rpm_min": 1000.0,
		"rpm_opt": 4800.0,
		"rpm_max": 9000.0,
		"clutch_slip_rpm": 2000.0,
		"primary_ratio": 8.236,
		"reverse_ratio": 3.375,
		"upshift_rpm": 7000.0,
		"downshift_rpm": 3200.0,
		"clutch_delay": 0.1,
		"gear_ratios": [3.375, 2.25, 1.5, 1.3],
		"gear_count": 4,
	}


func _vehicle_desc() -> Dictionary:
	return {
		"chassis": {
			"shape": "box",
			"motion": "dynamic",
			"box_half_extents": [1.0, 0.4, 2.0],
			"position": [0.0, 1.0, 0.0],
			"mass": 1200.0,
			"stable_ordinal": 0x140000,
		},
		"up": [0.0, 1.0, 0.0],
		"forward": [0.0, 0.0, 1.0],
		"wheels": [
			_wheel([0.8, -0.3, 1.2], true, false),
			_wheel([-0.8, -0.3, 1.2], true, false),
			_wheel([0.8, -0.3, -1.2], false, true),
			_wheel([-0.8, -0.3, -1.2], false, true),
		],
		"engine": _engine_desc(),
		"drive_mode": "native",
	}


## W8.1: the sea-chassis create/read path through the bridge: the decoded
## gravity factor 9.82/22, the verbatim payload mass and the pivot pose.
func test_sea_chassis_create_and_read() -> void:
	var bridge := _bridge_or_skip()
	if bridge == null:
		return # documented skip: the native extension is not loaded

	var added: Dictionary = bridge.add_sea_chassis({
		"hull": {
			"shape": "box",
			"box_half_extents": [2.0, 0.5, 10.0],
		},
		"mass": 80000.0,
		"inertia_diagonal": [3200000.0, 3200000.0, 3200000.0],
		"shape_center_of_mass": [0.0, 0.0, 0.0],
		"position": [3.0, 70.0, -4.0],
		"rotation": [0.0, 0.0, 0.0, 1.0],
		"gravity_factor": 9.82 / 22.0,
	})
	expect_eq(added["disposition"], "ok", "add_sea_chassis: %s" % str(added.get("error", {})))
	var handle: int = int(added.get("handle", -1))
	expect_eq(handle, 0, "first body handle is 0")
	expect_eq(bridge.body_count(), 1, "the sea chassis counts toward the body pool")

	var state: Dictionary = bridge.sea_chassis_state(handle)
	expect_eq(state["disposition"], "ok", "sea chassis state: %s" % str(state.get("error", {})))
	expect_true(abs(float(state["gravity_factor"]) - 9.82 / 22.0) < 1.0e-6,
		"decoded mGravityFactor 9.82/22")
	expect_true(abs(float(state["mass"]) - 80000.0) < 1.0e-2, "payload mass verbatim")
	var position: Array = state["position"]
	expect_eq(position.size(), 3, "position is a float triple")
	expect_true(abs(float(position[1]) - 70.0) < 1.0e-3, "pivot pose applied")

	var bad: Dictionary = bridge.sea_chassis_state(99)
	expect_eq(bad["disposition"], "error", "an unknown body handle is a structured error")


func test_vehicle_drive_through_the_bridge() -> void:
	begin_test("vehicle drive through the bridge")
	var bridge := _bridge_or_skip()
	if bridge == null:
		return # documented skip: the native extension is not loaded

	var ground: Dictionary = bridge.add_body(_ground_desc())
	expect_eq(ground["disposition"], "ok", "ground body accepted")

	var added: Dictionary = bridge.add_vehicle(_vehicle_desc())
	expect_eq(added["disposition"], "ok", "add_vehicle: %s" % str(added.get("error", {})))
	expect_eq(added["handle"], 0, "first vehicle handle is 0")
	expect_eq(bridge.vehicle_count(), 1, "one vehicle in the session")
	expect_eq(bridge.body_count(), 2, "the chassis counts toward the body pool")

	# Settle on the flat ground: four grounded wheels.
	for _i in 240:
		bridge.step()
	var settled: Dictionary = bridge.get_vehicle_state(0)
	expect_eq(settled["disposition"], "ok", "vehicle state readback")
	expect_eq(settled["grounded_wheels"], 4, "four wheels on the ground")
	expect_eq(settled["drive_mode"], "native", "native drive mode reported")
	var start_z: float = settled["position"][2]

	# Forward: throttle + the pure engine model's axle force.
	expect_eq(bridge.set_vehicle_input(0, {
		"throttle": 1.0, "steering": 0.0, "brake": 0.0, "handbrake": false,
	})["disposition"], "ok", "driver input accepted")
	expect_eq(bridge.set_vehicle_engine_state(0, {
		"engine_rpm": 3000.0,
		"clutch_slip_rpm": 800.0,
		"clutch_transmitted_torque": 150.0,
		"current_gear": 1,
	})["disposition"], "ok", "engine state accepted")
	expect_eq(bridge.set_vehicle_engine_output(0, {
		"axle_force": 5000.0, "engine_omega": 0.0,
	})["disposition"], "ok", "engine output accepted")
	for _i in 360:
		bridge.step()
	var driven: Dictionary = bridge.get_vehicle_state(0)
	expect_eq(driven["disposition"], "ok", "driven state readback")
	expect_true(driven["position"][2] > start_z + 1.0, "the chassis moved forward")
	expect_true(driven["linear_velocity"][2] > 0.5, "the chassis has forward velocity")
	expect_eq(driven["engine_state"]["engine_rpm"], 3000.0, "engine state carried")
	expect_eq(driven["engine_state"]["current_gear"], 1, "gear carried")
	expect_eq(driven["engine_output"]["axle_force"], 5000.0, "axle force carried")

	# Steering reaches the front wheels (native +1 = right; the sign is
	# negated inside the world at the Jolt call site only).
	expect_eq(bridge.set_vehicle_input(0, {
		"throttle": 1.0, "steering": 1.0, "brake": 0.0, "handbrake": false,
	})["disposition"], "ok", "steering input accepted")
	for _i in 240:
		bridge.step()
	var steered: Dictionary = bridge.get_vehicle_state(0)
	var any_steered := false
	for wheel: Dictionary in steered["wheels"]:
		any_steered = any_steered or wheel["steer_angle"] != 0.0
	expect_true(any_steered, "the steering input reached the wheels")

	# Reverse: brake to a stop, then a negative axle force moves the chassis
	# back along its forward axis.
	bridge.set_vehicle_input(0, {
		"throttle": 0.0, "steering": 0.0, "brake": 1.0, "handbrake": false,
	})
	bridge.set_vehicle_engine_output(0, {"axle_force": 0.0, "engine_omega": 0.0})
	for _i in 240:
		bridge.step()
	var stopped: Dictionary = bridge.get_vehicle_state(0)
	bridge.set_vehicle_input(0, {
		"throttle": -1.0, "steering": 0.0, "brake": 0.0, "handbrake": false,
	})
	bridge.set_vehicle_engine_output(0, {"axle_force": -5000.0, "engine_omega": 0.0})
	for _i in 360:
		bridge.step()
	var reversed: Dictionary = bridge.get_vehicle_state(0)
	var stopped_distance: float = (
		stopped["position"][0] * stopped["position"][0]
		+ stopped["position"][2] * stopped["position"][2])
	var reversed_distance: float = (
		reversed["position"][0] * reversed["position"][0]
		+ reversed["position"][2] * reversed["position"][2])
	expect_true(reversed_distance < stopped_distance, "the chassis moved back")


func test_vehicle_bridge_rejects_malformed_descriptions() -> void:
	begin_test("vehicle bridge rejects malformed descriptions")
	var bridge := _bridge_or_skip()
	if bridge == null:
		return # documented skip

	var bad_mode: Dictionary = bridge.add_vehicle({"drive_mode": "bogus"})
	expect_eq(bad_mode["disposition"], "error", "unknown drive mode rejected")
	expect_eq(bad_mode["handle"], -1, "no handle on error")

	var bad_wheels: Dictionary = bridge.add_vehicle({"wheels": [[0.0, 0.0, 0.0]]})
	expect_eq(bad_wheels["disposition"], "error", "a wheel list must hold exactly four")

	# No vehicle was created by the rejected calls.
	expect_eq(bridge.vehicle_count(), 0, "rejections never mutate the session")

	var missing: Dictionary = bridge.get_vehicle_state(9)
	expect_eq(missing["disposition"], "error", "out-of-range vehicle handle rejected")
	expect_eq(missing["position"], [], "no payload on error")
