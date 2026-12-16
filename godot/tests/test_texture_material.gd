extends "res://tests/test_case.gd"

const JCTextureMaterial = preload("res://scripts/texture_material.gd")

## Tests for the M2 material/texture resource foundation (implementation plan
## 5.1/5.4/M2, decoding reference 4.3). Synthetic data only, fully headless.


func _synthetic_rgba8(width: int, height: int) -> PackedByteArray:
	## Deterministic per-pixel pattern: r=x*8, g=y*8, b=128, a=255.
	var data := PackedByteArray()
	data.resize(width * height * 4)
	for y: int in range(height):
		for x: int in range(width):
			var offset: int = (y * width + x) * 4
			data[offset] = x * 8
			data[offset + 1] = y * 8
			data[offset + 2] = 128
			data[offset + 3] = 255
	return data


func test_image_from_rgba8_valid() -> void:
	var data := _synthetic_rgba8(4, 3)
	var image := JCTextureMaterial.image_from_rgba8(data, 4, 3)
	expect_true(image != null, "valid synthetic RGBA8 builds an image")
	if image == null:
		return
	expect_eq(image.get_width(), 4, "image width")
	expect_eq(image.get_height(), 3, "image height")
	expect_eq(image.get_format(), Image.FORMAT_RGBA8, "image format is RGBA8")
	# Top-down order preserved: row 0 column 0 is (0, 0, 128, 255).
	var first := image.get_pixel(0, 0)
	expect_true(is_equal_approx(first.r, 0.0), "first pixel red")
	expect_true(is_equal_approx(first.g, 0.0), "first pixel green")
	expect_true(is_equal_approx(first.b, 128.0 / 255.0), "first pixel blue")
	expect_true(is_equal_approx(first.a, 1.0), "first pixel alpha")
	# Row 1 column 2 is (16, 8, 128, 255): bytes land in top-down order.
	var middle := image.get_pixel(2, 1)
	expect_true(is_equal_approx(middle.r, 16.0 / 255.0), "second row red channel")
	expect_true(is_equal_approx(middle.g, 8.0 / 255.0), "second row green channel")


func test_image_from_rgba8_invalid_input_returns_null() -> void:
	expect_true(JCTextureMaterial.image_from_rgba8(_synthetic_rgba8(2, 2), 0, 2) == null, "zero width rejected")
	expect_true(JCTextureMaterial.image_from_rgba8(_synthetic_rgba8(2, 2), 2, -1) == null, "negative height rejected")
	expect_true(JCTextureMaterial.image_from_rgba8(PackedByteArray(), 2, 2) == null, "empty buffer rejected")
	# One byte short and one byte long are both rejected (tightly packed only).
	var data := _synthetic_rgba8(2, 2)
	var short_data := data.slice(0, data.size() - 1)
	expect_true(JCTextureMaterial.image_from_rgba8(short_data, 2, 2) == null, "short buffer rejected")
	var long_data := data.duplicate()
	long_data.push_back(0)
	expect_true(JCTextureMaterial.image_from_rgba8(long_data, 2, 2) == null, "long buffer rejected")


func test_image_from_rgba8_mipmaps_count() -> void:
	expect_true(JCTextureMaterial.image_from_rgba8(_synthetic_rgba8(2, 2), 2, 2, 0) == null, "mip count below 1 rejected")
	# 8x8 clamps to a 4-level extent chain (8,4,2,1); 5 would exceed it.
	expect_true(JCTextureMaterial.image_from_rgba8(_synthetic_rgba8(8, 8), 8, 8, 5) == null, "mip count above chain rejected")
	expect_eq(JCTextureMaterial.mip_chain_length(8, 8), 4, "8x8 chain has 4 levels")
	expect_eq(JCTextureMaterial.mip_chain_length(1, 1), 1, "1x1 chain has 1 level")
	expect_eq(JCTextureMaterial.mip_chain_length(3, 5), 3, "3x5 chain has 3 levels")
	var single := JCTextureMaterial.image_from_rgba8(_synthetic_rgba8(8, 8), 8, 8, 1)
	expect_true(single != null, "single-level 8x8 builds")
	if single != null:
		expect_eq(single.get_width(), 8, "single-level width")
	var mipped := JCTextureMaterial.image_from_rgba8(_synthetic_rgba8(8, 8), 8, 8, 4)
	expect_true(mipped != null, "full-chain 8x8 builds")
	if mipped != null:
		expect_eq(mipped.get_width(), 8, "mipped base width")
		expect_eq(mipped.get_height(), 8, "mipped base height")
		expect_eq(mipped.get_format(), Image.FORMAT_RGBA8, "mipped format is RGBA8")


func test_texture_from_image() -> void:
	var image := JCTextureMaterial.image_from_rgba8(_synthetic_rgba8(4, 3), 4, 3)
	expect_true(image != null, "fixture image builds")
	if image == null:
		return
	var texture := JCTextureMaterial.texture_from_image(image)
	expect_true(texture != null, "image wraps into an ImageTexture")
	if texture == null:
		return
	expect_eq(texture.get_width(), 4, "texture width")
	expect_eq(texture.get_height(), 3, "texture height")
	expect_true(JCTextureMaterial.texture_from_image(null) == null, "null image gives null texture")


func test_basic_material() -> void:
	var texture := JCTextureMaterial.texture_from_image(JCTextureMaterial.image_from_rgba8(_synthetic_rgba8(2, 2), 2, 2))
	expect_true(texture != null, "diffuse texture builds")
	var material := JCTextureMaterial.basic_material(texture)
	expect_true(material is StandardMaterial3D, "fallback material is a StandardMaterial3D")
	expect_true(material.albedo_texture == texture, "albedo texture assigned")
	expect_eq(String(material.get_meta(JCTextureMaterial.PROVENANCE_META, "")), JCTextureMaterial.PROVENANCE_NATIVE, "native provenance label")
	# Null diffuse is documented behaviour: a material without an albedo texture.
	var empty := JCTextureMaterial.basic_material(null)
	expect_true(empty != null, "null diffuse still yields a material")
	if empty != null:
		expect_true(empty.albedo_texture == null, "null diffuse leaves albedo unset")
		expect_eq(String(empty.get_meta(JCTextureMaterial.PROVENANCE_META, "")), JCTextureMaterial.PROVENANCE_NATIVE, "null diffuse keeps the provenance label")


func test_missing_texture() -> void:
	var texture := JCTextureMaterial.missing_texture()
	expect_true(texture != null, "missing texture is not null")
	if texture == null:
		return
	expect_eq(texture.get_width(), JCTextureMaterial.MISSING_TEXTURE_SIZE, "checker width is 8")
	expect_eq(texture.get_height(), JCTextureMaterial.MISSING_TEXTURE_SIZE, "checker height is 8")
	var image := texture.get_image()
	expect_true(image != null, "missing texture exposes its image")
	if image == null:
		return
	expect_eq(image.get_format(), Image.FORMAT_RGBA8, "checker format is RGBA8")
	# Block checker: (x/4 + y/4) even is magenta, odd is black.
	var top_left := image.get_pixel(0, 0)
	expect_true(top_left.is_equal_approx(JCTextureMaterial.MAGENTA), "pixel (0,0) is magenta")
	var top_right := image.get_pixel(5, 1)
	expect_true(top_right.is_equal_approx(JCTextureMaterial.BLACK), "pixel (5,1) is black")
	var bottom_right := image.get_pixel(7, 7)
	expect_true(bottom_right.is_equal_approx(JCTextureMaterial.MAGENTA), "pixel (7,7) is magenta")
	# Deterministic across calls: identical pixels and identical raw bytes.
	var second := JCTextureMaterial.missing_texture()
	expect_true(second != null and second == texture, "missing texture is cached and stable")
	var second_image := second.get_image()
	expect_true(second_image != null and second_image.get_data() == image.get_data(), "checker bytes are deterministic")
