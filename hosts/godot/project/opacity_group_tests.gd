extends Node

# Expected center pixels are the seven independent Chrome captures generated
# by Tools/oracle/check_opacity_groups_chrome.cjs, plus host alpha controls.
var checks := 0
var failures := 0
var results: Array = []
var output := OS.get_environment("WEVA_OPACITY_TEST_OUT")
var viewport: SubViewport
var doc: WevaDocument

func check_pixel(name: String, expected: Array) -> void:
    for i in 4:
        await RenderingServer.frame_post_draw
    var image := viewport.get_texture().get_image()
    var color := image.get_pixel(80, 50)
    var rgba := [roundi(color.r * 255), roundi(color.g * 255), roundi(color.b * 255), roundi(color.a * 255)]
    var passed := true
    for i in 4:
        passed = passed and abs(rgba[i] - expected[i]) <= 2
    checks += 1
    if not passed:
        failures += 1
        printerr("FAIL  ", name, ": ", rgba, " expected ", expected)
    results.append({"name": name, "pixel": rgba, "expected": expected, "passed": passed})
    if not output.is_empty():
        image.save_png(output.path_join(name + ".png"))

func _ready() -> void:
    if DisplayServer.get_name() == "headless":
        printerr("FAIL  opacity group pixel tests require a renderer")
        get_tree().quit(1)
        return
    if not output.is_empty():
        DirAccess.make_dir_recursive_absolute(output)
    viewport = SubViewport.new()
    viewport.size = Vector2i(200, 120)
    viewport.transparent_bg = true
    viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
    add_child(viewport)
    doc = WevaDocument.new()
    doc.document_size = Vector2(200, 120)
    viewport.add_child(doc)
    var cases := [
        ["overlap", "#a,#b{background:black}#b{left:60px}", "<div id=a></div><div id=b></div>", [128,0,0,255]],
        ["nested", "#a{opacity:.5;background:black}", "<div id=a></div>", [191,0,0,255]],
        ["descendant-backdrop", "#a{backdrop-filter:brightness(0)}", "<div id=a></div>", [255,0,0,255]],
        ["own-backdrop", "#parent{backdrop-filter:brightness(0)}", "", [128,0,0,255]],
        ["own-backdrop-opaque-fill", "#parent{backdrop-filter:brightness(0);background:blue}", "", [128,0,128,255]],
        ["local-backdrop", "#parent{background:blue}#a{backdrop-filter:brightness(0)}", "<div id=a></div>", [128,0,0,255]],
        ["nested-own-backdrop", "#a{opacity:.5;backdrop-filter:brightness(0)}", "<div id=a></div>", [255,0,0,255]],
    ]
    for row in cases:
        doc.css = "html,body{margin:0;width:100%;height:100%;background:red}#parent{position:absolute;inset:0;opacity:.5}#a,#b{position:absolute;left:40px;top:20px;width:80px;height:60px}" + row[1]
        doc.html = "<body><div id=parent>" + row[2] + "</div></body>"
        doc.update_document(0)
        await check_pixel(row[0], row[3])
    # Transparent child contents remain premultiplied; parent opacity is once.
    doc.css = "html,body{margin:0}#parent{opacity:.5}#a{width:200px;height:120px;background:rgba(255,0,0,.5)}"
    doc.html = "<div id=parent><div id=a></div></div>"
    doc.update_document(0)
    await check_pixel("transparent-alpha", [64,0,0,64])
    # Owner filter reads actual host canvas content, not only Weva's own page.
    var background := ColorRect.new()
    background.color = Color(0, 1, 0, 1)
    background.size = Vector2(200, 120)
    viewport.add_child(background)
    viewport.move_child(background, 0)
    doc.css = "html,body{margin:0}#parent{width:200px;height:120px;opacity:.5;backdrop-filter:brightness(0)}"
    doc.html = "<div id=parent></div>"
    doc.update_document(0)
    await check_pixel("host-backdrop", [0,128,0,255])
    background.color = Color(0, 0, 1, 1)
    await check_pixel("live-host-retained-group", [0,0,128,255])
    background.color = Color(0, 1, 0, 1)
    viewport.transparent_bg = false
    await check_pixel("opaque-host-backdrop", [0,128,0,255])
    # Replacing a grouped page must release the surfaces and restore ordinary paint.
    doc.css = "html,body{margin:0;background:blue}"
    doc.html = "<body></body>"
    doc.update_document(0)
    await check_pixel("removed-groups", [0,0,255,255])
    # Explicitly rejected, never silently approximated. The runner permits only
    # this known error line and verifies that the frame contains host pixels.
    doc.css = "html,body{margin:0}#parent{width:200px;height:120px;opacity:.5;backdrop-filter:brightness(0)}#a{width:200px;height:120px;backdrop-filter:brightness(.5)}"
    doc.html = "<div id=parent><div id=a></div></div>"
    doc.update_document(0)
    await check_pixel("unsupported-dependency", [0,255,0,255])
    if not output.is_empty():
        var file := FileAccess.open(output.path_join("pixels.json"), FileAccess.WRITE)
        file.store_string(JSON.stringify({"checks": checks, "failures": failures, "rows": results}, "  "))
    print("godot opacity groups: %d checks, %d failures" % [checks, failures])
    get_tree().quit(1 if failures else 0)
