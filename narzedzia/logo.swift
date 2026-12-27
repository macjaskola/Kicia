// Kicia - robi z grafika/logo.svg i grafika/napis.svg obrazek startowy dla jądra i ikonę programu.
//   swift narzedzia/logo.swift grafika jadro
// Wynik: jadro/logo.bin i jadro/logo.h (kafelki wielkości znaku konsoli, kolor z palety), grafika/ikona.png.
import AppKit

let CW = 20, CH = 40, COLS = 39, ROWS = 8	// kafelek i cały obrazek w kafelkach
let BG = (r: 0x14, g: 0x16, b: 0x1b)		// tło konsoli
let arg = CommandLine.arguments
guard arg.count == 3 else { print("użycie: logo.swift GRAFIKA JADRO"); exit(1) }
let cat = NSImage(contentsOfFile: arg[1] + "/logo.svg")!, word = NSImage(contentsOfFile: arg[1] + "/napis.svg")!

func bitmap(_ w: Int, _ h: Int, _ draw: () -> Void) -> NSBitmapImageRep {
	let r = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: w, pixelsHigh: h, bitsPerSample: 8, samplesPerPixel: 4,
		hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: w * 4, bitsPerPixel: 32)!
	let g = NSGraphicsContext(bitmapImageRep: r)!
	NSGraphicsContext.current = g; g.imageInterpolation = .high; draw(); g.flushGraphics()
	return r
}
func color(_ r: Int, _ g: Int, _ b: Int) -> NSColor { NSColor(deviceRed: CGFloat(r) / 255, green: CGFloat(g) / 255, blue: CGFloat(b) / 255, alpha: 1) }

let w = COLS * CW, h = ROWS * CH
let strip = bitmap(w, h) {
	color(BG.r, BG.g, BG.b).setFill(); NSRect(x: 0, y: 0, width: w, height: h).fill()
	cat.draw(in: NSRect(x: 0, y: 4, width: 312, height: 312))
	word.draw(in: NSRect(x: 18 * CW - 8, y: h - 5 * CH, width: 400, height: 160))
}
// Paleta: kolory podobne do siebie zastępuje najczęstszy z nich.
let d = strip.bitmapData!
var px = (0..<w * h).map { i in Int(d[i * 4]) << 16 | Int(d[i * 4 + 1]) << 8 | Int(d[i * 4 + 2]) }
var count: [Int: Int] = [:]
for p in px { count[p, default: 0] += 1 }
var step = 4, best: [Int: Int] = [:]
func bucket(_ c: Int) -> Int { ((c >> 16) / step) << 16 | ((c >> 8 & 255) / step) << 8 | (c & 255) / step }
while true {
	best = [:]
	for (c, n) in count { let b = bucket(c); if let o = best[b], (count[o]!, o) >= (n, c) { continue }; best[b] = c }
	if best.count <= 256 { break }
	step += 1
}
let palette = best.values.sorted(), index = Dictionary(uniqueKeysWithValues: palette.enumerated().map { ($1, $0) })
let img = px.map { UInt8(index[best[bucket($0)]!]!) }
// Kafelki: puste pomijamy, w spisie mają numer 0.
let empty = UInt8(index[best[bucket(BG.r << 16 | BG.g << 8 | BG.b)]!]!)
var tiles: [[UInt8]] = [], map: [[Int]] = []
for r in 0..<ROWS {
	map.append((0..<COLS).map { c in
		let t = (0..<CW * CH).map { img[(r * CH + $0 / CW) * w + c * CW + $0 % CW] }
		if t.allSatisfy({ $0 == empty }) { return 0 }
		tiles.append(t); return tiles.count
	})
}
var o = "/* Kicia - obrazek startowy. Plik robi narzedzia/logo.swift, nie poprawiaj go ręcznie. */\n#pragma once\n"
o += String(format: "#define LOGO_BG 0x%02x%02x%02x\t\t/* tło, na którym narysowano obrazek; takie samo ma konsola */\n", BG.r, BG.g, BG.b)
o += "#define LOGO_COLS \(COLS)\n#define LOGO_ROWS \(ROWS)\n#define LOGO_TEXT_COL 18\t/* tu zaczyna się napis */\n#define LOGO_TILES \(tiles.count)\n"
o += "/* numer kafelka od 1; 0 = puste miejsce */\nstatic const u8 logo_map[LOGO_ROWS][LOGO_COLS] = {\n"
o += map.map { "\t{ " + $0.map(String.init).joined(separator: ", ") + " },\n" }.joined()
o += "};\nstatic const u32 logo_palette[\(palette.count)] = {\n"
for i in stride(from: 0, to: palette.count, by: 12) {
	o += "\t" + palette[i..<min(i + 12, palette.count)].map { String(format: "0x%06x", $0) }.joined(separator: ", ") + ",\n"
}
o += "};\nextern const u8 logo_data[LOGO_TILES][\(CW * CH)];\n"
precondition(tiles.count < 256)
try! o.write(toFile: arg[2] + "/logo.h", atomically: true, encoding: .utf8)
try! Data(tiles.flatMap { $0 }).write(to: URL(fileURLWithPath: arg[2] + "/logo.bin"))

let icon = bitmap(1024, 1024) {
	let plate = NSBezierPath(roundedRect: NSRect(x: 100, y: 100, width: 824, height: 824), xRadius: 186, yRadius: 186)
	NSGradient(starting: color(0x34, 0x3a, 0x5e), ending: color(0x26, 0x2a, 0x46))!.draw(in: plate, angle: -90)
	cat.draw(in: NSRect(x: 172, y: 172, width: 680, height: 680))
}
try! icon.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: arg[1] + "/ikona.png"))
print("\(tiles.count) kafelków, \(palette.count) kolorów, \(tiles.count * CW * CH / 1024) KB")
if let p = ProcessInfo.processInfo.environment["PODGLAD"] {
	try! strip.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: p))
}
