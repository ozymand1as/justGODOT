extends SceneTree

## Standalone frame-4230 capture driver (playability plan W2.9).
##
## Usage (from the repository root, with the Godot binary on PATH or its
## absolute path; --script resolves against the godot project, so the tool
## path is ../tools/...):
##   godot --path godot --script ../tools/capture_frame4230.gd -- \
##       --frame4230=build/frame4230_capture.png
##
## Flags after `--` are the same ones game_root.gd documents:
##   --frame4230[=PATH]        enable capture and choose the PNG path
##                            (default build/frame4230_capture.png)
##   --frame4230-mission=ID    start a mission before capturing (A1M1)
##   --frame4230-warmup=N      rendered frames before the PNG (default 8)
##   --frame4230-size=WxH      window size (default 640x480, the oracle size)
##   --frame4230-keep-hud      keep the HUD (the baseline rendered it off)
##   --frame4230-keep-player   keep the player visuals (baseline: no player)
##   --frame4230-mask[=PATH]   also save the projected shadow-mask target and
##                            print its contract statistics (default
##                            build/frame4230_mask.png)
##
## The script forces capture mode on even without an explicit --frame4230
## flag, loads the project main scene and lets game_root.gd own the capture:
## it places the decoded frame-4230 camera, waits the deterministic warm-up
## and saves one PNG. Without a display server (--headless) game_root prints a
## labelled SKIP with the frontend instructions and this driver exits 0 -
## nothing is written. The gate itself is tools/frame4230_gate.py:
##   python3 tools/frame4230_gate.py --rendered <png> --reference \
##       <dev-tree>/out/render-origin/oracle-sw-4230.ppm
##
## Deterministic: frame counts only, no wall clock, no random input.

const MAIN_SCENE: String = "res://scenes/main.tscn"

var _started: bool = false


## SceneTree.root is not ready during _initialize(); the main scene is added
## on the first main-loop iteration (the run_tests.gd pattern).
func _initialize() -> void:
	pass


func _process(_delta: float) -> bool:
	if _started:
		# Capture mode quits the tree itself when the PNG is saved (or when
		# the headless skip is printed); keep the loop alive until then.
		return false
	_started = true
	var packed := load(MAIN_SCENE) as PackedScene
	if packed == null:
		print("frame4230 capture: ERROR (main scene %s missing)" % MAIN_SCENE)
		quit(2)
		return true
	var scene: Node = packed.instantiate()
	if scene == null:
		print("frame4230 capture: ERROR (main scene did not instantiate)")
		quit(2)
		return true
	# The driver's whole purpose is capture: force the mode on. set() keeps
	# this script independent of the game_root script type.
	scene.set("frame4230_capture_forced", true)
	get_root().add_child(scene)
	return false
