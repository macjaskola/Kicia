// Kicia - robi z pliku .ttf obrazki znaków dla konsoli jądra.
//   swift narzedzia/czcionka.swift obce/czcionka/DejaVuSansMono.ttf obce/czcionka/DejaVuSansMono-Bold.ttf jadro
// Wynik: jadro/czcionka.bin (obrazki, 4 bity krycia na piksel) i jadro/czcionka.h (które znaki gdzie leżą).
// Pliki wynikowe są w projekcie, więc do zbudowania jądra ten program nie jest potrzebny.
import CoreText
import CoreGraphics
import Foundation

let W = 20, H = 40, base = 9	// komórka i wysokość linii pisma nad jej dołem
let arg = CommandLine.arguments
guard arg.count == 4 else { print("użycie: czcionka.swift ZWYKLA.ttf POGRUBIONA.ttf KATALOG"); exit(1) }

typealias Img = [UInt8]		// W*H bajtów, 0-255
func canvas(_ draw: (CGContext) -> Void) -> Img {	// rysowanie z osią y w dół, jak w pamięci
	var px = Img(repeating: 0, count: W * H)
	px.withUnsafeMutableBytes { b in
		let c = CGContext(data: b.baseAddress, width: W, height: H, bitsPerComponent: 8, bytesPerRow: W,
			space: CGColorSpace(name: CGColorSpace.linearGray)!, bitmapInfo: CGImageAlphaInfo.none.rawValue)!
		c.setAllowsFontSmoothing(false); c.setShouldSmoothFonts(false)
		c.setFillColor(gray: 1, alpha: 1); c.setStrokeColor(gray: 1, alpha: 1)
		draw(c)
	}
	return px
}
func font(_ path: String) -> CTFont {
	let cg = CGFont(CGDataProvider(url: URL(fileURLWithPath: path) as CFURL)!)!
	let probe = CTFontCreateWithGraphicsFont(cg, 1000, nil, nil)
	var g = CGGlyph(0), u = UniChar(77), adv = CGSize.zero
	CTFontGetGlyphsForCharacters(probe, &u, &g, 1)
	CTFontGetAdvancesForGlyphs(probe, .horizontal, &g, &adv, 1)
	return CTFontCreateWithGraphicsFont(cg, 1000 * CGFloat(W) / adv.width, nil, nil)
}
func glyph(_ f: CTFont, _ cp: Int) -> Img? {
	var u = UniChar(cp), g = CGGlyph(0)
	guard CTFontGetGlyphsForCharacters(f, &u, &g, 1), g != 0 else { return nil }
	return canvas { c in var p = CGPoint(x: 0, y: CGFloat(base)); CTFontDrawGlyphs(f, &g, &p, 1, c) }
}

// ---- ramki i bloki: rysowane z prostokątów, żeby linie sąsiednich komórek się stykały ----
// Środek linii wypada w (11, 21); wszystkie brzegi są parzyste, więc po zmniejszeniu o połowę obraz jest ostry.
enum Pen: Int { case none, light, heavy, double }
struct Arms { var l = Pen.none, u = Pen.none, r = Pen.none, d = Pen.none }
func parse(_ name: String) -> Arms {
	var a = Arms(), pen = Pen.none, wait: [String] = []
	func set(_ w: String, _ p: Pen) {
		switch w {
		case "LEFT": a.l = p; case "RIGHT": a.r = p; case "UP": a.u = p; case "DOWN": a.d = p
		case "HORIZONTAL": a.l = p; a.r = p
		case "VERTICAL": a.u = p; a.d = p
		default: break
		}
	}
	let words = name.split(separator: " ").map(String.init)
	let pens: [String: Pen] = ["LIGHT": .light, "SINGLE": .light, "HEAVY": .heavy, "DOUBLE": .double]
	let prefix = pens[words[0]] != nil	// "LIGHT DOWN AND RIGHT" albo "DOWN LIGHT AND RIGHT HEAVY"
	for w in words {
		if let p = pens[w] { if prefix { pen = p } else { wait.forEach { set($0, p) }; wait = [] } }
		else if prefix { set(w, pen) } else { wait.append(w) }
	}
	return a
}
func box(_ cp: Int) -> Img {
	var px = Img(repeating: 0, count: W * H)
	func fill(_ x0: Int, _ x1: Int, _ y0: Int, _ y1: Int, _ v: UInt8 = 255) {
		for y in max(y0, 0)..<max(min(y1, H), 0) { for x in max(x0, 0)..<max(min(x1, W), 0) { px[y * W + x] = v } }
	}
	if cp >= 0x2580 {
		switch cp {
		case 0x2580: fill(0, W, 0, H / 2)
		case 0x2581...0x2588: fill(0, W, H - (cp - 0x2580) * H / 8, H)
		case 0x2589...0x258f: fill(0, (0x2590 - cp) * W / 8, 0, H)
		case 0x2590: fill(W / 2, W, 0, H)
		case 0x2591...0x2593: fill(0, W, 0, H, [68, 128, 187][cp - 0x2591])
		case 0x2594: fill(0, W, 0, H / 8)
		case 0x2595: fill(W - W / 8, W, 0, H)
		default:	// ćwiartki: 1 = lewa góra, 2 = prawa góra, 4 = lewy dół, 8 = prawy dół
			let q = [4, 8, 1, 13, 9, 7, 11, 2, 6, 14][cp - 0x2596]
			for i in 0..<4 where q >> i & 1 != 0 { fill(i % 2 * W / 2, (i % 2 + 1) * W / 2, i / 2 * H / 2, (i / 2 + 1) * H / 2) }
		}
		return px
	}
	let name = String(Unicode.Scalar(cp)!.properties.name!.dropFirst("BOX DRAWINGS ".count))
	if name.contains("DIAGONAL") {
		return canvas { c in
			c.setLineWidth(2)
			if cp != 0x2572 { c.move(to: CGPoint(x: -W, y: -H)); c.addLine(to: CGPoint(x: 2 * W, y: 2 * H)) }
			if cp != 0x2571 { c.move(to: CGPoint(x: -W, y: 2 * H)); c.addLine(to: CGPoint(x: 2 * W, y: -H)) }
			c.strokePath()
		}
	}
	let a = parse(name.replacingOccurrences(of: "ARC ", with: ""))
	if name.contains("ARC") {
		return canvas { c in
			c.translateBy(x: 0, y: CGFloat(H)); c.scaleBy(x: 1, y: -1)
			let x: CGFloat = a.r != .none ? 20 : 0, y: CGFloat = a.d != .none ? 40 : 0, m = CGPoint(x: 11, y: 21)
			c.setLineWidth(2); c.move(to: CGPoint(x: 11, y: y))
			c.addArc(tangent1End: m, tangent2End: CGPoint(x: x, y: 21), radius: 9)
			c.addLine(to: CGPoint(x: x, y: 21)); c.strokePath()
		}
	}
	if name.contains("DASH") {
		let n = name.contains("TRIPLE") ? 3 : name.contains("QUADRUPLE") ? 4 : 2, t = name.contains("HEAVY") ? 3 : 1
		for i in 0..<n {
			if name.contains("HORIZONTAL") { fill((2 * i * W + W / 2) / (2 * n), (2 * i * W + W / 2) / (2 * n) + W / n * 2 / 3, 21 - t, 21 + t) }
			else { fill(11 - t, 11 + t, (2 * i * H + H / 2) / (2 * n), (2 * i * H + H / 2) / (2 * n) + H / n * 2 / 3) }
		}
		return px
	}
	// Jedno ramię, zawsze liczone jako "w prawo"; put odbija je na właściwą stronę. Współrzędne względem środka.
	func arm(_ p: Pen, _ opp: Pen, _ near: Pen, _ far: Pen, _ put: (Int, Int, Int) -> Void) {
		// near = ramię prostopadłe po stronie ujemnej, far = po dodatniej
		func edge(_ q: Pen) -> Int { q == .heavy ? -3 : -1 }
		switch p {
		case .none: return
		case .light, .heavy:
			var s = min(near == .none ? -1 : edge(near), far == .none ? -1 : edge(far))
			if (near == .double || far == .double) && opp == .none { s = near == far ? 3 : -5 }
			let t = p == .heavy ? 3 : 1
			put(s, -t, t)
		case .double:
			for (side, other, y) in [(near, far, -5), (far, near, 3)] {
				let s = side == .double ? 3 : side != .none ? -1 : other == .double ? -5 : -1
				put(s, y, y + 2)
			}
		}
	}
	arm(a.r, a.l, a.u, a.d) { s, y0, y1 in fill(11 + s, W, 21 + y0, 21 + y1) }
	arm(a.l, a.r, a.u, a.d) { s, y0, y1 in fill(0, 11 - s, 21 + y0, 21 + y1) }
	arm(a.d, a.u, a.l, a.r) { s, x0, x1 in fill(11 + x0, 11 + x1, 21 + s, H) }
	arm(a.u, a.d, a.l, a.r) { s, x0, x1 in fill(11 + x0, 11 + x1, 0, 21 - s) }
	return px
}
func missing() -> Img {		// pusta ramka zamiast znaku, którego nie mamy
	var px = Img(repeating: 0, count: W * H)
	for y in 7..<32 { for x in 3..<17 where y < 9 || y >= 30 || x < 5 || x >= 15 { px[y * W + x] = 200 } }
	return px
}

let wanted: [ClosedRange<Int>] = [
	0x20...0x7e, 0xa0...0x17f, 0x192...0x192, 0x218...0x21b, 0x2c6...0x2c7, 0x2d8...0x2dd, 0x391...0x3c9,
	0x2010...0x2015, 0x2018...0x2022, 0x2026...0x2026, 0x2030...0x2030, 0x2032...0x2033, 0x2039...0x203a, 0x203c...0x203d,
	0x2070...0x2070, 0x2074...0x2079, 0x2080...0x2089, 0x20ac...0x20ac, 0x2116...0x2116, 0x2122...0x2122, 0x2126...0x2126,
	0x215b...0x215e, 0x2190...0x2199, 0x21b5...0x21b5, 0x21d0...0x21d4, 0x2202...0x2202, 0x2206...0x2206, 0x220f...0x220f,
	0x2211...0x2212, 0x2219...0x221a, 0x221e...0x221e, 0x222b...0x222b, 0x2248...0x2248, 0x2260...0x2261, 0x2264...0x2265,
	0x23ce...0x23ce, 0x25a0...0x25a1, 0x25aa...0x25ab, 0x25b2...0x25b3, 0x25b6...0x25b8, 0x25ba...0x25ba, 0x25bc...0x25bd,
	0x25c0...0x25c0, 0x25c4...0x25c4, 0x25c6...0x25c7, 0x25ca...0x25cb, 0x25cf...0x25cf, 0x25e6...0x25e6, 0x2605...0x2606,
	0x2610...0x2612, 0x2640...0x2640, 0x2642...0x2642, 0x2660...0x2660, 0x2663...0x2663, 0x2665...0x2666, 0x266a...0x266b,
	0x26a0...0x26a0, 0x2713...0x2718, 0x276f...0x276f, 0x27a4...0x27a4, 0xfb01...0xfb02 ]
let reg = font(arg[1]), bold = font(arg[2])
var cps: [Int] = [], imgs: [Img] = [], bolds: [Img] = [], none = [String]()
for r in wanted {
	for cp in r {
		guard let g = glyph(reg, cp) else { none.append(String(cp, radix: 16)); continue }
		cps.append(cp); imgs.append(g); bolds.append(glyph(bold, cp) ?? g)
	}
}
let n = cps.count
var ranges: [(Int, Int, Int)] = []
for (i, cp) in cps.enumerated() {
	if let l = ranges.last, l.1 == cp - 1 { ranges[ranges.count - 1].1 = cp } else { ranges.append((cp, cp, i)) }
}
ranges.append((0x2500, 0x259f, 2 * n))
ranges.sort { $0.0 < $1.0 }
let all = imgs + bolds + (0x2500...0x259f).map(box) + [missing()]
var bin = Data()
for g in all {
	for i in stride(from: 0, to: W * H, by: 2) {
		let q = { (v: UInt8) in UInt8((Int(v) * 15 + 127) / 255) }
		bin.append(q(g[i]) | q(g[i + 1]) << 4)		// młodsze 4 bity = lewy piksel
	}
}
var h = "/* Kicia - spis znaków w czcionka.bin. Plik robi narzedzia/czcionka.swift, nie poprawiaj go ręcznie. */\n#pragma once\n"
h += "#define FONT_W \(W)\n#define FONT_H \(H)\n#define FONT_BASE \(H - base)\t\t/* wiersz tuż pod linią pisma */\n#define FONT_BYTES \(W * H / 2)\n"
h += "#define FONT_BOLD \(n)\t\t/* znak pogrubiony = zwykły + tyle */\n#define FONT_MISSING \(all.count - 1)\n#define FONT_COUNT \(all.count)\n"
h += "/* od, do, numer pierwszego; rosnąco. Ramki (2500-259f) nie mają wersji pogrubionej. */\n"
h += "static const struct { u16 from, to, first; } font_ranges[] = {\n"
for i in stride(from: 0, to: ranges.count, by: 6) {
	h += "\t" + ranges[i..<min(i + 6, ranges.count)].map { String(format: "{ 0x%x, 0x%x, %d }", $0.0, $0.1, $0.2) }.joined(separator: ", ") + ",\n"
}
h += "};\nextern const u8 font_data[FONT_COUNT][FONT_BYTES];\n"
try! bin.write(to: URL(fileURLWithPath: arg[3] + "/czcionka.bin"))
try! h.write(toFile: arg[3] + "/czcionka.h", atomically: true, encoding: .utf8)
print("\(n) znaków w dwóch grubościach i 160 ramek, \(bin.count / 1024) KB; brak w czcionce: \(none.joined(separator: " "))")
