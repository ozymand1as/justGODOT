extends RefCounted

## Deterministic 256x256 pixel probe for the 17 M13 shader families
## (godot/shaders/*.gdshader) and the C6 frontend.shader_pixels gate
## (docs/known-gaps-plan.md).
##
## Every shader renders on the same fixed quad: a 4x4 QuadMesh at the origin,
## a Camera3D at (0, 0, 2) looking down -Z (its default basis), a black
## WorldEnvironment as the clear colour, and the fixed uniforms from
## fixed_uniforms(). Sampler inputs are procedural and deterministic (a warm
## 8-px checker diffuse, a flat normal, white masks and a blue env cube), so
## the same GPU + driver reproduces the same RGBA bytes.
##
## The per-shader 64-bit hash is FNV-1a over the RGBA8 pixels (rows top-down,
## R,G,B,A). A hash is evidence for one host, never a pinned golden: cross-GPU
## variance is explicitly out of scope for C6. Hashes are recorded only when
## the pixels were actually rendered; the headless dummy renderer reports the
## 17 shaders as "would render" and hashes nothing.

const JCShaderLibrary = preload("res://scripts/shader_library.gd")

## Fixed probe resolution (the C6 card) and the ignored output directory.
const PROBE_SIZE: Vector2i = Vector2i(256, 256)
const OUTPUT_DIR: String = "res://../build/shader_pixels"
const HASH_MANIFEST: String = "hashes.txt"

## FNV-1a 64-bit constants: offset basis 14695981039346656037 and prime
## 1099511628211, written as signed 64-bit ints because GDScript ints are
## signed 64-bit (the multiplication wraps two's-complement like uint64).
const FNV1A_64_OFFSET: int = -3750763034362895579
const FNV1A_64_PRIME: int = 1099511628211

## Coarse sanity floors: a shader must cover the quad and be visibly non-black.
const MIN_MEAN_LUMA: float = 0.01
const MIN_COVERAGE: float = 0.5

## Uniform values shared by every shader: the decoded M13 defaults, so the
## probe renders the translated formula and not a random material state.
## Samplers are assigned in fixed_uniforms().
const BASE_UNIFORMS: Dictionary = {
	"sun_ambient": Vector3(0.276105, 0.295636, 0.272198),
	"sun_diffuse": Vector3(0.386907, 0.360614, 0.350512),
	"sun_to_world": Vector3(0.293697, 0.813998, 0.501149),
	"light_color": Color(1.0, 1.0, 1.0, 1.0),
	"instance_color": Color(1.0, 1.0, 1.0, 1.0),
	"paint_color": Vector3(1.0, 1.0, 1.0),
	"specular_color": Vector3(1.0, 1.0, 1.0),
	"rev1w": 1.0,
	"rev2w": 0.0,
	"shadow_occlusion": 0.0,
	"use_vertex_color": 0.0,
	"use_alpha_cutoff": 0.0,
	"alpha_cutoff": 0.5,
	"vertex_color_bump": 0.0,
	"diffuse_scalar": 1.0,
	# Blue tint proves the emissive tint reaches the output (dominant b).
	"tint": Color(0.25, 0.5, 1.0, 1.0),
	# The shadow mask writes coverage only; mid grey keeps it non-black.
	"coverage_color": Vector3(0.5, 0.5, 0.5),
	"color4_x": 1.0,
	"overlay_c20": Vector3(0.207081, 0.22173, 0.204151),
	"mask_term_base": 0.6,
	"mask_term_scale": 0.4,
	"detail_uv_scale": 8.0,
	"fade_start_m": 32.0,
	"overlay_tiles": Vector2(2.0, 3.0),
	"overlay_extent_m": Vector2(128.0, 192.0),
	"overlay_tile_m": 64.0,
	"overlay_grid_verts": Vector2(17.0, 17.0),
	"overlay_grid_spacing_m": 4.0,
	"overlay_texture_mip": 2,
	"road_color_c4": Vector3(0.3, 0.26, 0.22),
	"mask_bias_c6_a": 0.25,
	"mask_scale_c7_a": 1.666666,
	"water_c8": Vector3(0.293598, 0.814033, 0.501149),
	"water_c9": Vector3(0.154765, 0.144245, 0.140208),
	"reflection_enabled": 0.0,
}

## Shaders whose env-cube tap is the whole output with the opaque probe texel
## (d.a = 1): facade, facade_bump and chrome. There is no dedicated sky shader
## among the 17 families, so these sky-reflection families stand in for the
## card's "sky" sanity: the blue env cube must dominate their output.
const SKY_ENV_SHADERS: Array[String] = [
	"res://shaders/jc_facade.gdshader",
	"res://shaders/jc_facade_bump.gdshader",
	"res://shaders/jc_chrome.gdshader",
]

## Expected dominant output channel for the coarse sanity check. Derived from
## the fixed uniforms, not guessed:
## * water: out = 2*fresnel*c9 with c9 = (0.1548, 0.1442, 0.1402) warm grey,
##   so red dominates whatever the fresnel scalar is;
## * emissive: texel * tint with tint = (0.25, 0.5, 1.0), so blue dominates;
## * sky/env-cube families: opaque probe texel + blue env cube, so blue.
const SANITY_DOMINANT: Dictionary = {
	"res://shaders/jc_water.gdshader": "r",
	"res://shaders/jc_emissive.gdshader": "b",
	"res://shaders/jc_facade.gdshader": "b",
	"res://shaders/jc_facade_bump.gdshader": "b",
	"res://shaders/jc_chrome.gdshader": "b",
}


## The 17 shader paths in the canonical library order.
static func shaders() -> Array[String]:
	return JCShaderLibrary.SHADERS


## True when this process has a real rendering driver. The headless display
## server runs the dummy renderer (empty adapter name); a GPU host reports its
## adapter. Nothing is ever claimed rendered when this is false.
static func rendering_available() -> bool:
	if DisplayServer.get_name() == "headless":
		return false
	var adapter: String = RenderingServer.get_video_adapter_name()
	return not adapter.is_empty() and adapter != "Dummy"


## Human-readable reason for the skip path ("" when rendering is available).
static func skip_reason() -> String:
	if DisplayServer.get_name() == "headless":
		return "headless display server (dummy renderer)"
	var adapter: String = RenderingServer.get_video_adapter_name()
	if adapter.is_empty() or adapter == "Dummy":
		return "no rendering adapter"
	return ""


## Expected dominant channel for a shader ("" = no channel assertion).
static func expected_dominant(shader_path: String) -> String:
	return String(SANITY_DOMINANT.get(shader_path, ""))


## Deterministic sampler inputs shared by every probe material.
static func make_probe_textures() -> Dictionary:
	return {
		"diffuse": _checker_texture(0.75),
		"diffuse_opaque": _checker_texture(1.0),
		"normal": _flat_texture(Color(0.5, 0.5, 1.0, 1.0)),
		"white": _flat_texture(Color(1.0, 1.0, 1.0, 1.0)),
		"env_cube": _uniform_env_cube(Color(0.25, 0.45, 1.0, 1.0)),
	}


## Warm 8-px checker: r > g > b everywhere, so the warm-channel assertions do
## not depend on the sampled texel. Alpha is the only varying input.
static func _checker_texture(alpha: float) -> ImageTexture:
	var image := Image.create_empty(64, 64, false, Image.FORMAT_RGBA8)
	for y: int in range(64):
		for x: int in range(64):
			var checker: float = 0.8 if (((x >> 3) + (y >> 3)) % 2 == 0) else 1.0
			image.set_pixel(x, y, Color(0.75 * checker, 0.55 * checker, 0.40 * checker, alpha))
	return ImageTexture.create_from_image(image)


static func _flat_texture(color: Color) -> ImageTexture:
	var image := Image.create_empty(4, 4, false, Image.FORMAT_RGBA8)
	image.fill(color)
	return ImageTexture.create_from_image(image)


## Six identical faces: deterministic and channel-unambiguous (blue).
static func _uniform_env_cube(color: Color) -> Cubemap:
	var images: Array[Image] = []
	for _face: int in range(6):
		var image := Image.create_empty(8, 8, false, Image.FORMAT_RGBA8)
		image.fill(color)
		images.append(image)
	var cube := Cubemap.new()
	cube.create_from_images(images)
	return cube


## The complete fixed uniform set for one shader: every uniform the shader
## declares is covered (the test asserts it), so no engine default leaks into
## the hash.
static func fixed_uniforms(shader_path: String, textures: Dictionary) -> Dictionary:
	var uniforms: Dictionary = BASE_UNIFORMS.duplicate(true)
	uniforms["texture_diffuse"] = textures["diffuse"]
	uniforms["texture_normal"] = textures["normal"]
	uniforms["texture_base"] = textures["diffuse"]
	uniforms["texture_detail"] = textures["diffuse"]
	uniforms["texture_weight"] = textures["diffuse"]
	uniforms["texture_overlay"] = textures["diffuse"]
	uniforms["shadow_mask"] = textures["white"]
	uniforms["texture_reflection"] = textures["white"]
	uniforms["env_cube"] = textures["env_cube"]
	if shader_path in SKY_ENV_SHADERS:
		# Opaque texel so the env-cube tap is the whole output.
		uniforms["texture_diffuse"] = textures["diffuse_opaque"]
	if shader_path == "res://shaders/jc_terrain_detail_overlay.gdshader":
		# The overlay family's t0 UV scale is 4 (terrain's is 8).
		uniforms["detail_uv_scale"] = 4.0
	return uniforms


static func build_material(shader: Shader, shader_path: String, textures: Dictionary) -> ShaderMaterial:
	var material := ShaderMaterial.new()
	material.shader = shader
	var uniforms := fixed_uniforms(shader_path, textures)
	for uniform_name: String in uniforms:
		material.set_shader_parameter(uniform_name, uniforms[uniform_name])
	return material


## Builds the offscreen probe (SubViewport + camera + quad + black clear) under
## parent and returns {viewport, quad, camera}. own_world_3d isolates it from
## whatever world the caller lives in.
static func build_probe_scene(parent: Node, size: Vector2i = PROBE_SIZE) -> Dictionary:
	var viewport := SubViewport.new()
	viewport.name = "ShaderPixelProbe"
	viewport.size = size
	viewport.own_world_3d = true
	viewport.transparent_bg = false
	viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	viewport.msaa_3d = Viewport.MSAA_DISABLED
	viewport.screen_space_aa = Viewport.SCREEN_SPACE_AA_DISABLED
	# Optional in 4.4: set() ignores a property this build does not have.
	viewport.set("use_taa", false)
	viewport.set("use_debanding", false)
	parent.add_child(viewport)

	var world_environment := WorldEnvironment.new()
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color(0.0, 0.0, 0.0, 1.0)
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	world_environment.environment = environment
	viewport.add_child(world_environment)

	var camera := Camera3D.new()
	camera.position = Vector3(0.0, 0.0, 2.0)
	camera.fov = 75.0
	camera.near = 0.05
	camera.far = 100.0
	camera.current = true
	viewport.add_child(camera)

	var quad := MeshInstance3D.new()
	var mesh := QuadMesh.new()
	mesh.size = Vector2(4.0, 4.0)
	quad.mesh = mesh
	quad.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	viewport.add_child(quad)

	return {"viewport": viewport, "quad": quad, "camera": camera}


## FNV-1a 64-bit over arbitrary bytes.
static func hash_bytes(bytes: PackedByteArray) -> int:
	var value: int = FNV1A_64_OFFSET
	for byte: int in bytes:
		value = (value ^ byte) * FNV1A_64_PRIME
	return value


## FNV-1a 64-bit over the RGBA8 pixels, row-major.
static func hash_image(image: Image) -> int:
	var rgba := image.duplicate() as Image
	rgba.convert(Image.FORMAT_RGBA8)
	return hash_bytes(rgba.get_data())


## Canonical unsigned 16-hex-digit form of the signed 64-bit hash. Godot's
## "%x" prints a leading '-' for negative ints, so the nibbles are formatted
## explicitly (arithmetic shift + mask keeps the two's-complement bits).
static func format_hash(value: int) -> String:
	var text: String = ""
	for index: int in range(16):
		var nibble: int = (value >> (60 - index * 4)) & 0xF
		text += "0123456789abcdef"[nibble]
	return text


## Coarse sanity: non-black, covered quad, and (when expected) the dominant
## channel. Returns the measured numbers with the failure list.
static func analyze_image(image: Image, dominant_expected: String = "") -> Dictionary:
	var rgba := image.duplicate() as Image
	rgba.convert(Image.FORMAT_RGBA8)
	var width: int = rgba.get_width()
	var height: int = rgba.get_height()
	var total: int = maxi(width * height, 1)
	var sum := Vector3.ZERO
	var lit: int = 0
	for y: int in range(height):
		for x: int in range(width):
			var color := rgba.get_pixel(x, y)
			sum += Vector3(color.r, color.g, color.b)
			if maxf(color.r, maxf(color.g, color.b)) > 0.02:
				lit += 1
	var mean: Vector3 = sum / float(total)
	var dominant: String = "r"
	if mean.y > mean.x and mean.y >= mean.z:
		dominant = "g"
	elif mean.z > mean.x and mean.z > mean.y:
		dominant = "b"
	var mean_luma: float = 0.2126 * mean.x + 0.7152 * mean.y + 0.0722 * mean.z
	var coverage: float = float(lit) / float(total)
	var failures: Array[String] = []
	if mean_luma < MIN_MEAN_LUMA:
		failures.append("mean luma %.4f below %.4f (black image)" % [mean_luma, MIN_MEAN_LUMA])
	if coverage < MIN_COVERAGE:
		failures.append("coverage %.3f below %.3f" % [coverage, MIN_COVERAGE])
	if not dominant_expected.is_empty() and dominant != dominant_expected:
		failures.append("dominant channel %s, expected %s (mean %.4f/%.4f/%.4f)" % [
			dominant, dominant_expected, mean.x, mean.y, mean.z])
	return {
		"mean_rgb": mean,
		"mean_luma": mean_luma,
		"dominant": dominant,
		"coverage": coverage,
		"failures": failures,
		"ok": failures.is_empty(),
	}


## Saves one rendered image and records its hash + sanity report. Never
## fabricates a hash: an empty viewport image returns an error entry.
static func capture_entry(shader_path: String, image: Image, output_dir: String) -> Dictionary:
	var shader_name: String = shader_path.get_file()
	if image == null or image.get_width() == 0 or image.get_height() == 0:
		return {
			"shader": shader_name,
			"png": "",
			"path": "",
			"hash": 0,
			"hash_hex": "",
			"sanity": {"ok": false, "failures": ["empty viewport image"]},
			"ok": false,
			"error": "empty viewport image",
		}
	var rgba := image.duplicate() as Image
	rgba.convert(Image.FORMAT_RGBA8)
	var hash_value: int = hash_bytes(rgba.get_data())
	var file_name: String = shader_name.get_basename() + ".png"
	var absolute_dir: String = output_dir_absolute(output_dir)
	var error: Error = DirAccess.make_dir_recursive_absolute(absolute_dir)
	if error != OK and error != ERR_ALREADY_EXISTS:
		return {
			"shader": shader_name,
			"png": file_name,
			"path": "",
			"hash": hash_value,
			"hash_hex": format_hash(hash_value),
			"sanity": analyze_image(rgba, expected_dominant(shader_path)),
			"ok": false,
			"error": error_string(error),
		}
	var path: String = absolute_dir.path_join(file_name)
	error = rgba.save_png(path)
	var sanity: Dictionary = analyze_image(rgba, expected_dominant(shader_path))
	return {
		"shader": shader_name,
		"png": file_name,
		"path": path if error == OK else "",
		"hash": hash_value,
		"hash_hex": format_hash(hash_value),
		"sanity": sanity,
		"ok": error == OK and bool(sanity.get("ok", false)),
		"error": "" if error == OK else error_string(error),
	}


## res:// and user:// paths become absolute; anything else is used as given.
static func output_dir_absolute(configured: String) -> String:
	if configured.begins_with("res://") or configured.begins_with("user://"):
		return ProjectSettings.globalize_path(configured).simplify_path()
	return configured


## The headless report: exactly which shaders would render, and nothing hashed.
static func skip_report() -> Dictionary:
	var lines: Array[String] = []
	for path: String in shaders():
		var expected: String = expected_dominant(path)
		var note: String = "" if expected.is_empty() else " (dominant sanity %s)" % expected
		lines.append("[SKIP] %s: would render %dx%d%s" % [
			path.get_file(), PROBE_SIZE.x, PROBE_SIZE.y, note])
	var count: int = shaders().size()
	var label := "shader pixels: SKIP (%s): %d/%d shaders parse; 0 rendered, %d would render" % [
		skip_reason(), count, count, lines.size()]
	return {
		"disposition": "skipped",
		"reason": skip_reason(),
		"shader_count": count,
		"rendered": 0,
		"would_render": lines.size(),
		"lines": lines,
		"label": label,
		"manifest": "",
	}


## Deterministic hash manifest (one line per rendered shader, library order).
static func manifest_text(entries: Array) -> String:
	var lines: Array[String] = [
		"# shader_pixels: 64-bit FNV-1a over RGBA8 %dx%d; cross-GPU variance is out of scope"
			% [PROBE_SIZE.x, PROBE_SIZE.y],
	]
	for entry: Dictionary in entries:
		var state: String = "ok" if bool(entry.get("ok", false)) else "FAILED"
		lines.append("%s %s %s" % [
			str(entry.get("png", "")), str(entry.get("hash_hex", "")), state])
	return "\n".join(lines) + "\n"


## Writes HASH_MANIFEST into output_dir; returns the absolute path ("" on error).
static func write_manifest(output_dir: String, entries: Array) -> String:
	var absolute_dir: String = output_dir_absolute(output_dir)
	var error: Error = DirAccess.make_dir_recursive_absolute(absolute_dir)
	if error != OK and error != ERR_ALREADY_EXISTS:
		return ""
	var path: String = absolute_dir.path_join(HASH_MANIFEST)
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		return ""
	file.store_string(manifest_text(entries))
	file.close()
	return path


## Synchronous capture used by the test suite on a rendering host: builds the
## probe, renders every shader with force_draw, saves the PNGs + manifest and
## returns the entries. Headless returns skip_report() and writes nothing.
static func run_capture(tree: SceneTree, output_dir: String) -> Dictionary:
	if not rendering_available():
		return skip_report()
	if tree == null or tree.root == null:
		return {"disposition": "error", "error": "no scene tree", "entries": [], "rendered": 0}
	var scene: Dictionary = build_probe_scene(tree.root)
	var viewport: SubViewport = scene["viewport"]
	var quad: MeshInstance3D = scene["quad"]
	var textures: Dictionary = make_probe_textures()
	var entries: Array[Dictionary] = []
	for path: String in shaders():
		var shader := load(path) as Shader
		if shader == null:
			entries.append({
				"shader": path.get_file(), "png": "", "path": "", "hash": 0,
				"hash_hex": "", "sanity": {"ok": false, "failures": ["shader failed to load"]},
				"ok": false, "error": "shader failed to load",
			})
			continue
		quad.material_override = build_material(shader, path, textures)
		RenderingServer.force_draw(true)
		var image: Image = viewport.get_texture().get_image()
		entries.append(capture_entry(path, image, output_dir))
	var rendered: int = 0
	var failed: int = 0
	for entry: Dictionary in entries:
		if not String(entry.get("hash_hex", "")).is_empty():
			rendered += 1
		if not bool(entry.get("ok", false)):
			failed += 1
	var manifest: String = write_manifest(output_dir, entries)
	viewport.free()
	return {
		"disposition": "ok" if failed == 0 and rendered == shaders().size() else "failed",
		"entries": entries,
		"rendered": rendered,
		"failures": failed,
		"manifest": manifest,
	}
