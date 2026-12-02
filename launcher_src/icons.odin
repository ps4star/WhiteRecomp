// The launcher's icons: the SVG files of icons/ (24 x 24, stroked outlines), read and rasterized here -- no SVG library:
// the subset those files use (<path> with every command, arcs included; <line>, <rect> with rx, <circle>, <ellipse>,
// <polyline>, <polygon>; fill and stroke, stroke-width), flattened to polylines, then each pixel's coverage computed
// (a stroke: its distance to the outline against half the stroke's width, round caps and joins; a fill: 4 x 4 samples,
// nonzero winding). Rasterized at the size drawn (the window's scale), into a one-channel texture drawn in any color
// (Material.Coverage), kept per name and size. Also the app's logo (appimage_icon.png, scaled down to the size drawn).
// The same file in the three launchers.
package launcher

import "core:image/png"
import "core:math"
import "core:strconv"
import "core:strings"
import "shared:iv_system/ren"
import ui "shared:iv_ui"

@(private = "file")
ICON_FILES := #load_directory("icons")
@(private = "file")
LOGO_PNG := #load("appimage_icon.png")

icon_ren: ^ren.Renderer // (set by main once the window is open)
@(private = "file")
icon_cache: map[string]ren.Texture // "name@size"

// draws the icon `name` (icons/<name>.svg) in c, as large as fits r, centred in it
draw_icon :: proc(g: ^Gui, name: string, r: ui.Rect, c: ren.Color) {
	size := min(r.w, r.h)
	if size <= 0 || icon_ren == nil {return}
	key := strings.concatenate({name, "@", int_str(size)}, context.temp_allocator)
	tex, ok := icon_cache[key]
	if !ok {
		src := ""
		for f in ICON_FILES {if f.name == strings.concatenate({name, ".svg"}, context.temp_allocator) {src = string(f.data)}}
		if src == "" {return}
		pix := svg_raster(src, size, context.temp_allocator)
		t, made := ren.texture_create(icon_ren, {width = size, height = size, format = .R8, filter = .Linear, wrap = .Clamp, pixels = pix})
		if !made {return}
		icon_cache[strings.clone(key)] = t
		tex = t
	}
	ren.draw_image(g.dl, tex, {r.x + (r.w - size) / 2, r.y + (r.h - size) / 2, size, size}, ren.FULL_UV, ink(g, c), .Coverage) // (the launcher's text colors: widgets.odin ink)
}

// the app's logo (its icon), as large as fits r
draw_logo :: proc(g: ^Gui, r: ui.Rect) {
	size := min(r.w, r.h)
	if size <= 0 || icon_ren == nil {return}
	key := strings.concatenate({"@logo@", int_str(size)}, context.temp_allocator)
	tex, ok := icon_cache[key]
	if !ok {
		img, err := png.load_from_bytes(LOGO_PNG, {.alpha_add_if_missing}, context.temp_allocator)
		if err != nil || img.channels != 4 || img.depth != 8 {return}
		src := img.pixels[:]
		// (an area average down to the size drawn: sharper than letting the GPU minify 256 pixels)
		out := make([]u8, size * size * 4, context.temp_allocator)
		for y in 0 ..< size {
			for x in 0 ..< size {
				x0, x1 := x * img.width / size, max((x + 1) * img.width / size, x * img.width / size + 1)
				y0, y1 := y * img.height / size, max((y + 1) * img.height / size, y * img.height / size + 1)
				acc: [4]f32
				for sy in y0 ..< y1 {
					for sx in x0 ..< x1 {
						p := src[(sy * img.width + sx) * 4:]
						a := f32(p[3]) / 255
						acc += {f32(p[0]) * a, f32(p[1]) * a, f32(p[2]) * a, a} // (premultiplied while averaging)
					}
				}
				n := f32((x1 - x0) * (y1 - y0))
				o := out[(y * size + x) * 4:]
				a := acc[3] / n
				for k in 0 ..< 3 {o[k] = a > 0 ? u8(clamp(acc[k] / n / a, 0, 255)) : 0}
				o[3] = u8(clamp(a * 255 + 0.5, 0, 255))
			}
		}
		t, made := ren.texture_create(icon_ren, {width = size, height = size, format = .RGBA8, filter = .Linear, wrap = .Clamp, pixels = out})
		if !made {return}
		icon_cache[strings.clone(key)] = t
		tex = t
	}
	ren.draw_image(g.dl, tex, {r.x + (r.w - size) / 2, r.y + (r.h - size) / 2, size, size})
}

icons_destroy :: proc() {
	if icon_ren == nil {return}
	for k, t in icon_cache {ren.texture_destroy(icon_ren, t); delete(k)}
	clear(&icon_cache)
}

// the icon of a tab (the sidebar and the page's title)
tab_icon :: proc(t: Tab) -> string {
	switch t {
	case .Home: return "home"
	case .Cross: return "code"
	case .Game_Options: return "gamepad"
	case .Build_Options: return "sliders"
	case .Features: return "layers"
	case .Input: return "keyboard"
	}
	return "layers"
}

// the icon of a section heading in a card (by its English name)
section_icon :: proc(name: string) -> string {
	switch name {
	case "Display": return "monitor"
	case "Graphics": return "image"
	case "Audio & Controls": return "volume"
	case "Cutscenes": return "film"
	case "Steam": return "cloud"
	case "Performance": return "gauge"
	case "Compiler", "Build": return "code"
	case "Optimization": return "zap"
	case "Debugging": return "bug"
	case "Graphics Driver": return "chip"
	case "Language": return "globe"
	case "Save Folders": return "folder"
	case "HD Textures": return "layers"
	case "Button Icons", "Controller": return "gamepad"
	case "Keyboard": return "keyboard"
	case "Hard Mode": return "flame"
	case "HD Models+": return "box"
	case "Body Sculpting": return "user"
	case "Boosters": return "star"
	case "Console DLC": return "package"
	case "Cross-Compile Settings": return "chip"
	case "Requirements": return "list"
	}
	return "layers"
}

@(private = "file")
int_str :: proc(v: int) -> string {
	buf := make([]u8, 24, context.temp_allocator)
	return strconv.write_int(buf, i64(v), 10)
}

// ---------------------------------------------------------------------------------------------- SVG
@(private = "file")
Poly :: struct {
	pts:    [dynamic][2]f32,
	closed: bool,
	fill:   bool,
	stroke: f32, // its width (0: none)
}

// the coverage of the SVG `src` at size x size pixels (one byte a pixel, rows from the top)
@(private = "file")
svg_raster :: proc(src: string, size: int, allocator := context.allocator) -> []u8 {
	context.allocator = context.temp_allocator
	view: [4]f32 = {0, 0, 24, 24}
	root_sw: f32 = 2
	root_fill := false
	polys := make([dynamic]Poly)
	rest := src
	for {
		a := strings.index_byte(rest, '<')
		if a < 0 {break}
		rest = rest[a + 1:]
		b := strings.index_byte(rest, '>')
		if b < 0 {break}
		tag := rest[:b]
		rest = rest[b + 1:]
		if len(tag) == 0 || tag[0] == '/' || tag[0] == '?' || tag[0] == '!' {continue}
		name_end := strings.index_any(tag, " \t\r\n/")
		name := name_end < 0 ? tag : tag[:name_end]
		if name == "svg" {
			if vb := attr(tag, "viewBox"); vb != "" {
				nums := numbers(vb)
				if len(nums) == 4 {view = {nums[0], nums[1], nums[2], nums[3]}}
			}
			if sw := attr(tag, "stroke-width"); sw != "" {root_sw = num(sw)}
			rf := attr(tag, "fill")
			root_fill = rf != "" && rf != "none"
			continue
		}
		fill := root_fill
		if f := attr(tag, "fill"); f != "" {fill = f != "none"}
		sw := root_sw
		if s := attr(tag, "stroke-width"); s != "" {sw = num(s)}
		if attr(tag, "stroke") == "none" {sw = 0}
		start := len(polys)
		switch name {
		case "path":
			path_polys(&polys, attr(tag, "d"))
		case "line":
			p := Poly{}
			append(&p.pts, [2]f32{num(attr(tag, "x1")), num(attr(tag, "y1"))}, [2]f32{num(attr(tag, "x2")), num(attr(tag, "y2"))})
			append(&polys, p)
		case "polyline", "polygon":
			nums := numbers(attr(tag, "points"))
			p := Poly{closed = name == "polygon"}
			for i := 0; i + 1 < len(nums); i += 2 {append(&p.pts, [2]f32{nums[i], nums[i + 1]})}
			append(&polys, p)
		case "rect":
			x, y, w, h := num(attr(tag, "x")), num(attr(tag, "y")), num(attr(tag, "width")), num(attr(tag, "height"))
			rx := num(attr(tag, "rx"))
			if attr(tag, "rx") == "" {rx = num(attr(tag, "ry"))}
			rx = min(rx, w / 2, h / 2)
			if rx <= 0 {
				p := Poly{closed = true}
				append(&p.pts, [2]f32{x, y}, [2]f32{x + w, y}, [2]f32{x + w, y + h}, [2]f32{x, y + h})
				append(&polys, p)
			} else {
				path_polys(&polys, fmt_rect_path(x, y, w, h, rx))
			}
		case "circle", "ellipse":
			cx, cy := num(attr(tag, "cx")), num(attr(tag, "cy"))
			rx, ry := num(attr(tag, "r")), num(attr(tag, "r"))
			if name == "ellipse" {rx, ry = num(attr(tag, "rx")), num(attr(tag, "ry"))}
			p := Poly{closed = true}
			for i in 0 ..< 48 {
				t := f32(i) / 48 * math.TAU
				append(&p.pts, [2]f32{cx + rx * math.cos(t), cy + ry * math.sin(t)})
			}
			append(&polys, p)
		case:
			continue
		}
		for &p in polys[start:] {p.fill = fill; p.stroke = sw}
	}

	// to pixels
	sc := f32(size) / max(view[2], view[3])
	for &p in polys {
		for &q in p.pts {q = (q - [2]f32{view[0], view[1]}) * sc}
		p.stroke *= sc
	}
	out := make([]u8, size * size, allocator)
	for y in 0 ..< size {
		for x in 0 ..< size {
			px := [2]f32{f32(x) + 0.5, f32(y) + 0.5}
			cov: f32 = 0
			for &p in polys {
				if p.stroke > 0 && cov < 1 {
					d := dist_poly(p, px)
					cov = max(cov, clamp(p.stroke / 2 + 0.5 - d, 0, 1))
				}
				if p.fill && cov < 1 && len(p.pts) >= 3 {
					hits := 0
					for sy in 0 ..< 4 {
						for sx in 0 ..< 4 {
							if winding(p, {f32(x) + (f32(sx) + 0.5) / 4, f32(y) + (f32(sy) + 0.5) / 4}) != 0 {hits += 1}
						}
					}
					cov = max(cov, f32(hits) / 16)
				}
			}
			out[y * size + x] = u8(cov * 255 + 0.5)
		}
	}
	return out
}

// the distance from q to the outline p (its segments; closed: the last back to the first)
@(private = "file")
dist_poly :: proc(p: Poly, q: [2]f32) -> f32 {
	best := f32(1e9)
	n := len(p.pts)
	if n == 1 {d := q - p.pts[0]; return math.sqrt(d.x * d.x + d.y * d.y)}
	segs := p.closed ? n : n - 1
	for i in 0 ..< segs {
		a, b := p.pts[i], p.pts[(i + 1) % n]
		ab := b - a
		l2 := ab.x * ab.x + ab.y * ab.y
		t: f32 = l2 > 0 ? clamp(((q - a).x * ab.x + (q - a).y * ab.y) / l2, 0, 1) : 0
		d := q - (a + ab * t)
		best = min(best, d.x * d.x + d.y * d.y)
	}
	return math.sqrt(best)
}

// the nonzero winding number of p (as closed) around q
@(private = "file")
winding :: proc(p: Poly, q: [2]f32) -> int {
	w := 0
	n := len(p.pts)
	for i in 0 ..< n {
		a, b := p.pts[i], p.pts[(i + 1) % n]
		if a.y <= q.y {
			if b.y > q.y && (b.x - a.x) * (q.y - a.y) - (q.x - a.x) * (b.y - a.y) > 0 {w += 1}
		} else if b.y <= q.y && (b.x - a.x) * (q.y - a.y) - (q.x - a.x) * (b.y - a.y) < 0 {w -= 1}
	}
	return w
}

// an attribute's value in a tag ("" if it has none)
@(private = "file")
attr :: proc(tag, name: string) -> string {
	s := tag
	for {
		i := strings.index(s, name)
		if i < 0 {return ""}
		before_ok := i == 0 || strings.is_space(rune(s[i - 1]))
		after := s[i + len(name):]
		if before_ok && strings.has_prefix(after, "=\"") {
			v := after[2:]
			if e := strings.index_byte(v, '"'); e >= 0 {return v[:e]}
			return ""
		}
		s = s[i + len(name):]
	}
}

@(private = "file")
num :: proc(s: string) -> f32 {v, _ := strconv.parse_f32(strings.trim_space(s)); return v}

// the numbers in a list ("1 2,3-4.5.5e1": 1, 2, 3, -4.5, 5)
@(private = "file")
numbers :: proc(s: string) -> [dynamic]f32 {
	out := make([dynamic]f32)
	i := 0
	for i < len(s) {
		v, n, ok := scan_num(s[i:])
		if ok {append(&out, v); i += n} else {i += 1}
	}
	return out
}

// a number at the start of s: its value and length (ok false: none there -- separators are skipped by the caller)
@(private = "file")
scan_num :: proc(s: string) -> (v: f32, n: int, ok: bool) {
	i := 0
	if i < len(s) && (s[i] == '-' || s[i] == '+') {i += 1}
	digits, dot := 0, false
	for i < len(s) {
		c := s[i]
		if c >= '0' && c <= '9' {digits += 1; i += 1} else if c == '.' && !dot {dot = true; i += 1} else {break}
	}
	if digits == 0 {return 0, 0, false}
	if i < len(s) && (s[i] == 'e' || s[i] == 'E') {
		j := i + 1
		if j < len(s) && (s[j] == '-' || s[j] == '+') {j += 1}
		if j < len(s) && s[j] >= '0' && s[j] <= '9' {
			for j < len(s) && s[j] >= '0' && s[j] <= '9' {j += 1}
			i = j
		}
	}
	val, _ := strconv.parse_f32(s[:i])
	return val, i, true
}

@(private = "file")
fmt_rect_path :: proc(x, y, w, h, r: f32) -> string {
	b := strings.builder_make()
	f :: proc(b: ^strings.Builder, v: f32) {strings.write_f32(b, v, 'f'); strings.write_byte(b, ' ')}
	strings.write_string(&b, "M"); f(&b, x + r); f(&b, y)
	strings.write_string(&b, "H"); f(&b, x + w - r)
	strings.write_string(&b, "A"); f(&b, r); f(&b, r); strings.write_string(&b, "0 0 1 "); f(&b, x + w); f(&b, y + r)
	strings.write_string(&b, "V"); f(&b, y + h - r)
	strings.write_string(&b, "A"); f(&b, r); f(&b, r); strings.write_string(&b, "0 0 1 "); f(&b, x + w - r); f(&b, y + h)
	strings.write_string(&b, "H"); f(&b, x + r)
	strings.write_string(&b, "A"); f(&b, r); f(&b, r); strings.write_string(&b, "0 0 1 "); f(&b, x); f(&b, y + h - r)
	strings.write_string(&b, "V"); f(&b, y + r)
	strings.write_string(&b, "A"); f(&b, r); f(&b, r); strings.write_string(&b, "0 0 1 "); f(&b, x + r); f(&b, y)
	strings.write_string(&b, "Z")
	return strings.to_string(b)
}

// a path's subpaths as polylines (curves and arcs flattened)
@(private = "file")
path_polys :: proc(out: ^[dynamic]Poly, d: string) {
	cur, start, last_ctrl: [2]f32
	last_cmd: u8 = 0
	p := Poly{}
	flush :: proc(out: ^[dynamic]Poly, p: ^Poly) {
		if len(p.pts) > 0 {append(out, p^)}
		p^ = Poly{}
	}
	i := 0
	cmd: u8 = 0
	args := make([dynamic]f32)
	need :: proc(c: u8) -> int {
		switch c | 0x20 {
		case 'm', 'l', 't': return 2
		case 'h', 'v': return 1
		case 'c': return 6
		case 's', 'q': return 4
		case 'a': return 7
		}
		return 0
	}
	for i <= len(d) {
		// the next command letter (or more numbers for the same command)
		for i < len(d) && (d[i] == ' ' || d[i] == ',' || d[i] == '\t' || d[i] == '\n' || d[i] == '\r') {i += 1}
		if i < len(d) && ((d[i] >= 'a' && d[i] <= 'z') || (d[i] >= 'A' && d[i] <= 'Z')) && d[i] != 'e' && d[i] != 'E' {
			cmd = d[i]
			i += 1
			if cmd | 0x20 == 'z' {
				if len(p.pts) > 0 {p.closed = true; flush(out, &p)}
				cur = start
				last_cmd = 'z'
				continue
			}
		} else if i >= len(d) {
			break
		}
		k := need(cmd)
		if k == 0 {i += 1; continue}
		clear(&args)
		for len(args) < k {
			for i < len(d) && (d[i] == ' ' || d[i] == ',' || d[i] == '\t' || d[i] == '\n' || d[i] == '\r') {i += 1}
			if i >= len(d) {break}
			// (an arc's two flags may be written without separators: "0 01 5 5")
			if cmd | 0x20 == 'a' && (len(args) == 3 || len(args) == 4) && (d[i] == '0' || d[i] == '1') {
				append(&args, f32(d[i] - '0'))
				i += 1
				continue
			}
			v, n, ok := scan_num(d[i:])
			if !ok {break}
			append(&args, v)
			i += n
		}
		if len(args) < k {break}
		rel := cmd >= 'a'
		base := rel ? cur : [2]f32{0, 0}
		if cmd | 0x20 != 'm' && len(p.pts) == 0 {append(&p.pts, cur)} // (drawing on after a closepath: from where it ended)
		switch cmd | 0x20 {
		case 'm':
			flush(out, &p)
			cur = base + {args[0], args[1]}
			start = cur
			append(&p.pts, cur)
			cmd = rel ? 'l' : 'L' // (numbers after a moveto are linetos)
		case 'l':
			cur = base + {args[0], args[1]}
			append(&p.pts, cur)
		case 'h':
			cur.x = (rel ? cur.x : 0) + args[0]
			append(&p.pts, cur)
		case 'v':
			cur.y = (rel ? cur.y : 0) + args[0]
			append(&p.pts, cur)
		case 'c', 's':
			c1, c2, e: [2]f32
			if cmd | 0x20 == 'c' {
				c1, c2, e = base + {args[0], args[1]}, base + {args[2], args[3]}, base + {args[4], args[5]}
			} else {
				c1 = (last_cmd | 0x20 == 'c' || last_cmd | 0x20 == 's') ? cur * 2 - last_ctrl : cur
				c2, e = base + {args[0], args[1]}, base + {args[2], args[3]}
			}
			for t in 1 ..= 16 {
				u := f32(t) / 16
				m := 1 - u
				append(&p.pts, cur * (m * m * m) + c1 * (3 * m * m * u) + c2 * (3 * m * u * u) + e * (u * u * u))
			}
			last_ctrl = c2
			cur = e
		case 'q', 't':
			c, e: [2]f32
			if cmd | 0x20 == 'q' {
				c, e = base + {args[0], args[1]}, base + {args[2], args[3]}
			} else {
				c = (last_cmd | 0x20 == 'q' || last_cmd | 0x20 == 't') ? cur * 2 - last_ctrl : cur
				e = base + {args[0], args[1]}
			}
			for t in 1 ..= 12 {
				u := f32(t) / 12
				m := 1 - u
				append(&p.pts, cur * (m * m) + c * (2 * m * u) + e * (u * u))
			}
			last_ctrl = c
			cur = e
		case 'a':
			e := base + {args[5], args[6]}
			arc_points(&p, cur, e, args[0], args[1], args[2], args[3] != 0, args[4] != 0)
			cur = e
		}
		last_cmd = cmd
	}
	flush(out, &p)
}

// an SVG arc from a to b (radii rx, ry, rotated phi degrees; large-arc and sweep flags), its points (not a) appended
@(private = "file")
arc_points :: proc(p: ^Poly, a, b: [2]f32, rx_in, ry_in, phi_deg: f32, large, sweep: bool) {
	rx, ry := abs(rx_in), abs(ry_in)
	if rx == 0 || ry == 0 || a == b {append(&p.pts, b); return}
	phi := phi_deg * math.PI / 180
	cp, sp := math.cos(phi), math.sin(phi)
	// (the SVG spec's endpoint to center conversion, F.6.5)
	h := (a - b) / 2
	x1p := cp * h.x + sp * h.y
	y1p := -sp * h.x + cp * h.y
	lam := (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry)
	if lam > 1 {s := math.sqrt(lam); rx *= s; ry *= s}
	num_ := rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p
	den := rx * rx * y1p * y1p + ry * ry * x1p * x1p
	co := den > 0 ? math.sqrt(max(0, num_ / den)) : 0
	if large == sweep {co = -co}
	cxp := co * rx * y1p / ry
	cyp := -co * ry * x1p / rx
	mid := (a + b) / 2
	c := [2]f32{cp * cxp - sp * cyp + mid.x, sp * cxp + cp * cyp + mid.y}
	ang :: proc(u, v: [2]f32) -> f32 {
		a := math.atan2(u.x * v.y - u.y * v.x, u.x * v.x + u.y * v.y)
		return a
	}
	t1 := ang({1, 0}, {(x1p - cxp) / rx, (y1p - cyp) / ry})
	dt := ang({(x1p - cxp) / rx, (y1p - cyp) / ry}, {(-x1p - cxp) / rx, (-y1p - cyp) / ry})
	if !sweep && dt > 0 {dt -= math.TAU} else if sweep && dt < 0 {dt += math.TAU}
	steps := max(4, int(abs(dt) / (math.PI / 16)))
	for i in 1 ..= steps {
		t := t1 + dt * f32(i) / f32(steps)
		x, y := rx * math.cos(t), ry * math.sin(t)
		append(&p.pts, [2]f32{cp * x - sp * y + c.x, sp * x + cp * y + c.y})
	}
	p.pts[len(p.pts) - 1] = b
}
