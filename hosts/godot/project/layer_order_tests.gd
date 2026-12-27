extends Node

# Two host fixes the core cannot test, because both live in how the Godot
# host delivers events and builds canvas items.
#
# Reload during delivery: a handler that replaces the document while its own
# event is being delivered. Element handles restart with the new tree, and the
# host went on to write the old event's value back through the old handle --
# into whichever new element had inherited that index.
#
# Layer order: a `mix-blend-mode` run needs its own canvas item for its
# material, and it was a CHILD of the node's item. Godot draws a parent's
# commands before its children, so a normal element painted after the blended
# one appeared beneath it. Needs a real renderer; skipped headless.
#
# Paint order around the page: its layers were ordered by z index, which Godot
# sorts across the whole canvas, so a page with an opacity group, a blend mode
# or a backdrop filter covered the nodes that come after it.

var checks := 0
var failures := 0
var viewport: SubViewport
var doc: WevaDocument
var model := {}
var reloads := 0

func check(ok: bool, message: String) -> void:
	checks += 1
	if not ok:
		failures += 1
		printerr("FAIL  ", message)

func reload(_id: String) -> void:
	reloads += 1
	# The same shape, so the old field's handle now names this one. It has a
	# value of its own and no data yet, so a write through the stale handle
	# shows up as a new "Other" entry.
	doc.html = '<input id="other" data-model="Other" value="fresh">'

func type_text(text: String) -> void:
	for c in text:
		for pressed in [true, false]:
			var event := InputEventKey.new()
			event.keycode = OS.find_keycode_from_string(c.to_upper())
			event.unicode = c.unicode_at(0)
			event.pressed = pressed
			viewport.push_input(event, true)

func _reload_during_delivery() -> void:
	doc = WevaDocument.new()
	doc.document_size = Vector2(320, 120)
	doc.css = "input{display:block;width:200px;height:30px}"
	doc.html = '<input id="field" data-model="Name" on-input="reload">'
	model = {"Name": "a"}
	doc.data = model
	doc.set_controller(self)
	viewport.add_child(doc)
	await get_tree().process_frame
	doc.set_focus("#field")
	doc.update_document(0)
	type_text("z")
	doc.update_document(0)
	await get_tree().process_frame
	check(reloads == 1, "the handler ran and reloaded (%d)" % reloads)
	check(not model.has("Other"), "nothing was written through the stale handle: %s" % str(model))
	doc.queue_free()
	await get_tree().process_frame

func _blend_layer_order() -> void:
	if DisplayServer.get_name() == "headless":
		print("godot layer order: pixel check skipped (headless)")
		return
	viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	viewport.transparent_bg = false
	var view := WevaDocument.new()
	view.document_size = Vector2(200, 100)
	view.css = "html,body{margin:0;background:rgb(255,255,255)} div{position:absolute;top:0;height:100px}"
	view.html = '<div style="left:0;width:120px;background:rgb(0,0,255);mix-blend-mode:multiply"></div>' + \
		'<div style="left:0;width:60px;background:rgb(255,0,0)"></div>'
	viewport.add_child(view)
	for i in 4:
		await RenderingServer.frame_post_draw
	var image := viewport.get_texture().get_image()
	var later := image.get_pixel(30, 50)
	var blended := image.get_pixel(90, 50)
	check(later.r > 0.9 and later.g < 0.1 and later.b < 0.1, "the element painted after a blended one is on top: %s" % str(later))
	check(blended.b > 0.9 and blended.r < 0.1, "the blended element still multiplies over white: %s" % str(blended))
	view.queue_free()

func _pixel(at: Vector2i) -> Color:
	for i in 4:
		await RenderingServer.frame_post_draw
	return viewport.get_texture().get_image().get_pixelv(at)

func _is_green(color: Color) -> bool:
	return color.g > 0.9 and color.r < 0.1 and color.b < 0.1

func _later_nodes_cover_a_layered_page() -> void:
	if DisplayServer.get_name() == "headless":
		return
	for effect in ["opacity:.5", "mix-blend-mode:multiply", "backdrop-filter:invert(1)"]:
		var view := WevaDocument.new()
		view.document_size = Vector2(200, 100)
		view.css = "html,body{margin:0;background:rgb(255,255,255)} div{position:absolute;left:0;top:0;width:200px;height:100px;background:rgb(255,0,0)}"
		view.html = '<div style="%s"></div><div style="left:150px"></div>' % effect
		# A child of the document, then a sibling and a second document after it.
		var child := ColorRect.new()
		child.color = Color(0, 1, 0)
		child.size = Vector2(40, 100)
		view.add_child(child)
		viewport.add_child(view)
		var sibling := ColorRect.new()
		sibling.color = Color(0, 1, 0)
		sibling.position = Vector2(50, 0)
		sibling.size = Vector2(40, 100)
		viewport.add_child(sibling)
		var second := WevaDocument.new()
		second.position = Vector2(100, 0)
		second.document_size = Vector2(40, 100)
		second.css = "html,body{margin:0;height:100%;background:rgb(0,255,0)}"
		second.html = "<body></body>"
		viewport.add_child(second)
		var color := await _pixel(Vector2i(20, 50))
		check(_is_green(color), "%s: the document's own child node is on top: %s" % [effect, str(color)])
		color = await _pixel(Vector2i(70, 50))
		check(_is_green(color), "%s: a later sibling is on top: %s" % [effect, str(color)])
		color = await _pixel(Vector2i(120, 50))
		check(_is_green(color), "%s: a later document is on top: %s" % [effect, str(color)])
		color = await _pixel(Vector2i(170, 50))
		check(color.r > 0.9 and color.g < 0.1, "%s: the page itself is drawn: %s" % [effect, str(color)])
		for node in [view, sibling, second]:
			node.queue_free()
		await get_tree().process_frame

# A blended box and the plain one after it take a layer each, so these pass 4096: the highest z index
# Godot accepts, past which a layer used to land beneath the page.
func _many_layers_keep_their_order() -> void:
	if DisplayServer.get_name() == "headless":
		return
	var view := WevaDocument.new()
	view.document_size = Vector2(200, 100)
	view.css = "html,body{margin:0;background:rgb(255,255,255)} div,b,p{position:absolute;margin:0;left:0;top:0;width:200px;height:100px} div{background:rgb(255,0,0);mix-blend-mode:multiply} b{background:rgb(255,0,0)} p{background:rgb(0,255,0)}"
	view.html = "<div></div><b></b>".repeat(2100) + "<p></p>"
	viewport.add_child(view)
	var color := await _pixel(Vector2i(100, 50))
	check(_is_green(color), "the last of 4200 layers is on top: %s" % str(color))
	view.queue_free()
	await get_tree().process_frame

func _ready() -> void:
	viewport = SubViewport.new()
	viewport.size = Vector2i(320, 120)
	add_child(viewport)
	await _reload_during_delivery()
	await _blend_layer_order()
	await _later_nodes_cover_a_layered_page()
	await _many_layers_keep_their_order()
	print("godot layer order: %d checks, %d failures" % [checks, failures])
	get_tree().quit(1 if failures else 0)
