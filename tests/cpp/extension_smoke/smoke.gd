extends SceneTree

const EXPECTED_COMMIT := "714c9e2c165db2dcb7e6ea57e62a04204d3cfbfa"
const EXPECTED_LABELS := ["decoded", "oracle-measured", "native", "fallback", "unknown"]


func _fail(message: String) -> void:
	push_error("JC_EXTENSION_SMOKE_FAIL: " + message)
	quit(1)


func _initialize() -> void:
	var probe := JCProbe.new()
	if probe == null:
		_fail("JCProbe.new() returned null")
		return
	var info: Dictionary = probe.get_build_info()
	if info.get("name", "") != "just_godot":
		_fail("unexpected name: %s" % [info])
		return
	if str(info.get("version", "")) == "":
		_fail("empty version")
		return
	if info.get("cxx_standard", "") != "C++20":
		_fail("unexpected C++ standard: %s" % [info.get("cxx_standard", "")])
		return
	if info.get("godot_cpp_commit", "") != EXPECTED_COMMIT:
		_fail("unexpected godot-cpp commit: %s" % [info.get("godot_cpp_commit", "")])
		return
	if str(info.get("build_type", "")) == "":
		_fail("empty build type")
		return
	var labels: Array = info.get("provenance_labels", [])
	if labels != EXPECTED_LABELS:
		_fail("unexpected provenance labels: %s" % [labels])
		return
	print("JC_EXTENSION_SMOKE_OK name=%s version=%s build_type=%s" % [
		info.get("name", ""), info.get("version", ""), info.get("build_type", "")
	])
	quit(0)
