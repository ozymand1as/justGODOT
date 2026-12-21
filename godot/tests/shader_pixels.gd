extends "res://tests/test_case.gd"

const JCGameRoot = preload("res://scripts/game_root.gd")
const JCShaderLibrary = preload("res://scripts/shader_library.gd")
const ShaderPixelProbe = preload("res://scripts/shader_pixel_probe.gd")

## C6 frontend.shader_pixels harness tests (docs/known-gaps-plan.md).
##
## Headless (the dummy renderer) these prove 17/17 shaders load and that the
## pixel probe skips cleanly: it reports exactly which shaders would render,
## hashes nothing and writes no PNG. A rendering host runs the same suite and
## additionally renders all 17 at 256x256, records the 64-bit hashes and
## applies the coarse sanity assertions. Cross-GPU variance is out of scope:
## the hashes are evidence for one host, never pinned goldens.


func test_parse_shader_pixels_args() -> void:
	begin_test("parse_shader_pixels_args")
	var defaults: Dictionary = JCGameRoot.parse_shader_pixels_args(PackedStringArray())
	expect_false(bool(defaults["enabled"]), "capture off without the flag")
	expect_eq(String(defaults["output_dir"]), "res://../build/shader_pixels", "default output dir")

	var bare: Dictionary = JCGameRoot.parse_shader_pixels_args(
		PackedStringArray(["--shader-pixels"]))
	expect_true(bool(bare["enabled"]), "bare flag enables")
	expect_eq(String(bare["output_dir"]), "res://../build/shader_pixels", "bare flag keeps the default")

	var inline: Dictionary = JCGameRoot.parse_shader_pixels_args(
		PackedStringArray(["--shader-pixels=build/probe"]))
	expect_eq(String(inline["output_dir"]), "build/probe", "inline dir")

	var separate: Dictionary = JCGameRoot.parse_shader_pixels_args(
		PackedStringArray(["--shader-pixels", "build/other", "--unrelated=1"]))
	expect_eq(String(separate["output_dir"]), "build/other", "separate dir")

	var empty_value: Dictionary = JCGameRoot.parse_shader_pixels_args(
		PackedStringArray(["--shader-pixels="]))
	expect_true(bool(empty_value["enabled"]), "empty value still enables")
	expect_eq(String(empty_value["output_dir"]), "res://../build/shader_pixels", "empty value keeps the default")

	# res:// is globalized to an absolute path outside the project; the
	# default lands in the ignored build/ directory.
	var absolute: String = ShaderPixelProbe.output_dir_absolute("res://../build/shader_pixels")
	expect_true(absolute.is_absolute_path(), "res:// is globalized")
	expect_true(absolute.ends_with("build/shader_pixels"), "default ends in build/shader_pixels")


func test_all_17_shaders_load_with_fixed_uniforms() -> void:
	begin_test("all_17_shaders_load_with_fixed_uniforms")
	expect_eq(JCShaderLibrary.SHADERS.size(), 17, "library declares 17 shaders")
	expect_eq(ShaderPixelProbe.shaders().size(), 17, "probe covers the library")
	var parse_failures: Array[String] = JCShaderLibrary.failures()
	expect_true(parse_failures.is_empty(), "all shaders parse (%s)" % str(parse_failures))

	var textures: Dictionary = ShaderPixelProbe.make_probe_textures()
	var uncovered: Array[String] = []
	var unsettable: Array[String] = []
	for path: String in ShaderPixelProbe.shaders():
		var shader := load(path) as Shader
		if shader == null:
			uncovered.append("%s (does not load)" % path.get_file())
			continue
		var uniforms: Dictionary = ShaderPixelProbe.fixed_uniforms(path, textures)
		for uniform: Dictionary in shader.get_shader_uniform_list():
			var uniform_name: String = String(uniform.get("name", ""))
			if not uniforms.has(uniform_name):
				uncovered.append("%s:%s" % [path.get_file(), uniform_name])
		var material: ShaderMaterial = ShaderPixelProbe.build_material(shader, path, textures)
		for fixed_name: String in ShaderPixelProbe.fixed_uniforms(path, textures):
			if material.get_shader_parameter(fixed_name) == null:
				unsettable.append("%s:%s" % [path.get_file(), fixed_name])
	expect_true(uncovered.is_empty(), "every declared uniform is fixed (%s)" % str(uncovered))
	expect_true(unsettable.is_empty(), "every fixed uniform reaches the material (%s)" % str(unsettable))

	# Deterministic sampler inputs: a second generation hashes identically.
	var again: Dictionary = ShaderPixelProbe.make_probe_textures()
	for key: String in ["diffuse", "diffuse_opaque", "normal", "white"]:
		var first_texture: ImageTexture = textures[key]
		var second_texture: ImageTexture = again[key]
		expect_eq(
			ShaderPixelProbe.hash_image(first_texture.get_image()),
			ShaderPixelProbe.hash_image(second_texture.get_image()),
			"texture %s is deterministic" % key)
	var cube: Cubemap = textures["env_cube"]
	var cube_again: Cubemap = again["env_cube"]
	expect_eq(cube.get_layers(), 6, "env cube has six faces")
	for layer: int in range(cube.get_layers()):
		expect_eq(
			ShaderPixelProbe.hash_image(cube.get_layer_data(layer)),
			ShaderPixelProbe.hash_image(cube_again.get_layer_data(layer)),
			"env cube face %d is deterministic" % layer)


func test_hash_is_fnv1a_64() -> void:
	begin_test("hash_is_fnv1a_64")
	var hash_value: int = ShaderPixelProbe.hash_bytes("hello".to_utf8_buffer())
	expect_eq(hash_value, -6615550055289275125, "FNV-1a 64 of 'hello'")
	expect_eq(ShaderPixelProbe.format_hash(hash_value), "a430d84680aabd0b", "canonical 16-hex form")
	expect_eq(ShaderPixelProbe.format_hash(0), "0000000000000000", "zero pads to 16 digits")
	expect_eq(ShaderPixelProbe.format_hash(-1), "ffffffffffffffff", "negative is two's-complement")
	expect_eq(
		ShaderPixelProbe.hash_bytes(PackedByteArray()),
		ShaderPixelProbe.FNV1A_64_OFFSET,
		"empty input is the offset basis")


func test_pixel_probe_renders_or_skips() -> void:
	begin_test("pixel_probe_renders_or_skips")
	# The real (git-ignored) capture directory: on a rendering host the 17 PNGs
	# and hashes.txt are the C6 evidence; headless must leave it untouched.
	var output_dir: String = ShaderPixelProbe.output_dir_absolute(ShaderPixelProbe.OUTPUT_DIR)
	var before: Dictionary = snapshot_files(output_dir)
	var available: bool = ShaderPixelProbe.rendering_available()
	var result: Dictionary = ShaderPixelProbe.run_capture(scene_tree, output_dir)
	if not available:
		expect_eq(String(result.get("disposition", "")), "skipped", "headless skips")
		expect_eq(int(result.get("shader_count", 0)), 17, "skip covers 17 shaders")
		var lines: Array = result.get("lines", [])
		expect_eq(lines.size(), 17, "one would-render line per shader")
		var seen: Dictionary = {}
		for line: String in lines:
			print(line)
			for path: String in ShaderPixelProbe.shaders():
				if line.contains(path.get_file()):
					seen[path.get_file()] = true
		expect_eq(seen.size(), 17, "every shader is named in the skip report")
		expect_eq(int(result.get("rendered", -1)), 0, "no hash is recorded")
		expect_eq(snapshot_files(output_dir), before, "headless writes no PNG or manifest")
		print(String(result.get("label", "")))
	else:
		expect_eq(String(result.get("disposition", "")), "ok", "rendering host renders")
		expect_eq(int(result.get("rendered", 0)), 17, "17/17 shaders rendered")
		var entries: Array = result.get("entries", [])
		expect_eq(entries.size(), 17, "one entry per shader")
		for entry: Dictionary in entries:
			print("shader pixels: %s %s" % [entry.get("png", ""), entry.get("hash_hex", "")])
			var sanity: Dictionary = entry.get("sanity", {})
			expect_true(bool(entry.get("ok", false)),
				"%s sanity %s" % [entry.get("shader", ""), str(sanity.get("failures", []))])
		expect_true(FileAccess.file_exists(output_dir.path_join(ShaderPixelProbe.HASH_MANIFEST)), "manifest written")
		print("shader pixels written to %s" % output_dir)


func test_shader_pixels_capture_headless_skip() -> void:
	begin_test("shader_pixels_capture_headless_skip")
	if DisplayServer.get_name() != "headless":
		expect_true(true, "not headless: the skip path is covered by the headless run")
		return
	var root := JCGameRoot.new()
	scene_tree.root.add_child(root)
	var output_dir: String = create_temp_dir("shader_pixels_mode")
	var options: Dictionary = JCGameRoot.parse_shader_pixels_args(
		PackedStringArray(["--shader-pixels=" + output_dir]))

	var started: Dictionary = root.start_shader_pixels_capture(options, false)
	expect_eq(String(started.get("disposition", "")), "skipped", "headless start skips")
	expect_eq(String(started.get("reason", "")), "headless display server (dummy renderer)", "skip reason")
	expect_true(String(started.get("label", "")).contains("SKIP"), "labelled skip")
	var instructions: String = String(started.get("instructions", ""))
	expect_true(instructions.contains("--shader-pixels"), "instructions name the user-run flag")
	expect_true(instructions.contains("build/shader_pixels"), "instructions name the output dir")
	expect_false(root.shader_pixels_capture_active, "capture loop stays inactive")
	expect_true(list_file_names(output_dir).is_empty(), "headless writes nothing")

	remove_tree(output_dir)
	root.free()
