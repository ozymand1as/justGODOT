extends SceneTree

## Headless loader/validator for the M13 material-parity shaders
## (godot/shaders/*.gdshader, docs/next-steps.md step 12 part 1).
##
## Additive: no existing script, scene or test references this file; it is
## the parse-check entry point and the future ShaderMaterial wiring
## reference (see godot/shaders/README.md).
##
## Usage:
##   godot --headless --path godot --script res://scripts/shader_library.gd
##   # exits 0 when every shader loads, 1 otherwise
##
##   const JCShaderLibrary = preload("res://scripts/shader_library.gd")
##   var result: Dictionary = JCShaderLibrary.load_all()
##   # result = { "res://shaders/<name>.gdshader": Shader | null, ... }
##
## Note: load() parses the shader TEXT (shader_type, render modes, uniform
## declarations and hints), and the headless dummy renderer's
## shader_set_code additionally compiles/type-checks the GLSL (it caught
## a vec3×vec4 type error headlessly). Pixels still require frontend
## verification on a GPU (godot/shaders/README.md).

## Every translated shader family file (names match the original material
## families — see godot/shaders/README.md for the family map).
const SHADERS: Array[String] = [
	"res://shaders/jc_terrain_ps11.gdshader",
	"res://shaders/jc_diffuse.gdshader",
	"res://shaders/jc_diffuse_bump.gdshader",
	"res://shaders/jc_facade.gdshader",
	"res://shaders/jc_facade_bump.gdshader",
	"res://shaders/jc_window.gdshader",
	"res://shaders/jc_chrome.gdshader",
	"res://shaders/jc_carpaint.gdshader",
	"res://shaders/jc_specular.gdshader",
	"res://shaders/jc_vegetation_bump.gdshader",
	"res://shaders/jc_vegetation_tex1a.gdshader",
	"res://shaders/jc_decal.gdshader",
	"res://shaders/jc_skinned.gdshader",
	"res://shaders/jc_emissive.gdshader",
	"res://shaders/jc_water.gdshader",
	"res://shaders/jc_shadow_mask.gdshader",
	"res://shaders/jc_terrain_detail_overlay.gdshader",
]


## Loads every shader; returns { path: Shader | null }. null = load/parse
## failure (Godot prints the shader error to the console).
static func load_all() -> Dictionary:
	var result: Dictionary = {}
	for path: String in SHADERS:
		var resource: Resource = load(path)
		result[path] = resource if resource is Shader else null
	return result


## Paths whose shader failed to load or parse (empty = all parse).
##
## A shader text/parse error makes load() return a Shader with an EMPTY
## uniform list (the dummy renderer's shader_set_code also prints
## "SHADER ERROR" to the console); every M13 shader declares at least one
## uniform, so an empty list is treated as a failure here.
static func failures() -> Array[String]:
	var failed: Array[String] = []
	for path: String in SHADERS:
		var resource: Resource = load(path)
		if not (resource is Shader):
			failed.append(path)
		elif (resource as Shader).get_shader_uniform_list().is_empty():
			failed.append(path)
	return failed


## Main-loop runner for the --script CLI check above (mirrors
## tests/run_tests.gd: run on the first iteration, then quit).
var _ran: bool = false


func _process(_delta: float) -> bool:
	if _ran:
		return true
	_ran = true
	var failed: Array[String] = failures()
	for path: String in SHADERS:
		var resource: Resource = load(path)
		var uniforms: Array = []
		if resource is Shader:
			uniforms = (resource as Shader).get_shader_uniform_list()
		if resource is Shader and not uniforms.is_empty():
			print("[PASS] %s (%d uniforms)" % [path.get_file(), uniforms.size()])
		else:
			print("[FAIL] %s" % path)
	print("")
	if failed.is_empty():
		print("All %d M13 shaders parse + compile (headless dummy renderer; pixels still frontend-verify)." % SHADERS.size())
		quit(0)
	else:
		print("%d of %d shader(s) FAILED to parse." % [failed.size(), SHADERS.size()])
		quit(1)
	return true
