// Randomizer (Features & Mods > Randomizer): the game's tables shuffled or varied from a seed, at each write of the
// .cfg, never the install -- the tables go through the same overlay as Hard Mode's (mods.odin mods_apply: changed
// entries appended to the archive as <data>/mods/sys/white_img*.win32.bin.xrcext, the filelist swapped in). The same
// seed and options always give the same game. Every table is changed from the archive's original each time, so a
// feature switched off -- or the whole Randomizer -- is the game's own table again, byte for byte (and with nothing on,
// mods_make removes the overlay: the game reads its own files).
//
// The features (settings.rando_feat / rando_mode, RANDO_FEATS), and what each changes. The tables are big-endian "WPD"
// tables; a !!strtypelist gives each record word's kind -- 0 bit fields packed from the low bit up, 1 float, 2 an
// offset into the table's !!string, 3 a 32-bit number:
//   Crystarium Stats      db/crystal/crystal_<chara>.wdb (uCPCost, sAbilityID, u4Role, u4CrystalStage, u8NodeType 1 HP,
//                         2 Strength, 3 Magic, 4 accessory slot, 5 ATB segment, 6 ability, 7 role level, u16NodeVal):
//                         the HP / Strength / Magic bonuses traded among the character's nodes of a stage (any role)
//   Crystarium Abilities  the abilities traded among a role's nodes (any stage)
//   ATB & Accessory Nodes each ATB segment and accessory slot node trades places with a stat node of its role, one
//                         stage earlier, the same or one later
//   CP Costs              uCPCost, each node's by a factor within the range
//   (the nodes that cost nothing -- each character's start -- and the role-level nodes always stay)
//   Enemy HP / Strength / db/resident/bt_chara_spec.wdb, the enemies' records (m...; 360 bytes): HP (u32 at 0x10),
//   Magic                 Magic (u16 0x10c), Strength (u16 0x10e), each by its own range (since 12-07; before, one
//                         Enemy Stats choice for the three -- an old settings line's "enemy" sets all three). Records
//                         of 100 HP or less (scripted targets) stay
//   Stagger & Chain       stagger point (u16 0x126, percent: 101..998 varied) and chain resistance (u32 0x24: 1..99)
//   Elemental Resistances fire, ice, thunder, water, wind, earth (4-bit: 0 normal, 1 weak, 2 halved, 3 resistant,
//                         4 immune, 5 absorbs; 0x128 high, 0x12f low, 0x12f high, 0x12e low, 0x12e high, 0x12d low).
//                         Shuffle: an enemy's own six traded among its elements; Random: drawn anew (weighted), one
//                         element at least that hurts. Enemies immune to all six (scripted) stay
//   Physical & Magic      physical (bits 3..5 of 0x100, the same scale; its other bits flags, kept) and magic (0x128
//                         low): Shuffle swaps the two, Random draws them anew -- never both immune
//   Debuff Resistances    percent bytes: curse 0x130, pain 131, imperil 132, slow 133, deprotect 134, poison 136, daze
//                         137, deshell 13b, defaith 13e, debrave 13f, dispel 140, and death (13c) for an enemy not
//                         immune to it (a boss's immunity to Death stays). Provoke (138) stays
//   Enemy Drops           common and rare drops (string offsets at 0xf0 / 0xf4): each kind traded among the enemies
//                         (key items stay)
//   Battle Shrouds        db/resident/bt_scene.wdb word 13 (an item string: the shroud a battle can leave -- or a
//                         story battle's fixed reward, which stays): the shrouds traded among the battles that have one
//   Encounters            btscene/wdb/entry/btscNNNNN.wdb (a battle's enemies and their places): a battle may get the
//                         formation of another battle of its arena (bt_scene words 3, 4) whose enemies are all among
//                         its own -- so only models the area already has. Not: bosses and scripted battles (bt_scene
//                         words 6, 7, 8, 11, 12 set; an enemy met in no other battle), chapters 1 and 2, Cie'th Stone
//                         missions (mission.wdb iBattleSceneNum). The filelist entries are pointed at the other battle's
//                         data (mods_apply's remaps): nothing is copied
//   Treasures             db/resident/treasurebox.wdb (sItemResourceId, iItemCount -- no item: gil): contents traded
//                         among the boxes, the Cie'th Stone missions' rewards (tre_ms_*) too; & Amounts: the amounts
//                         varied too. The shop passes and key items (key_*), the tutorial's Phoenix Down and a box that
//                         leads to another stay
//   Shop Items            db/resident/shop.wdb (sItemLabel1..32): every item a shop sells mapped to another sold item,
//                         the same in all of a shop's versions (each version still sells what the one before did)
//   Shop Passes           the same table's sFlagItemId: which pass opens which shop
//   Prices                db/resident/item.wdb uPurchasePrice and uSellPrice, each item's by one factor
//   Equipment Stats       db/resident/item_weapon.wdb: weapons' base Strength / Magic and gains per level, accessories'
//                         base value and gain per level (u16UnkVal5..7, i16AttackModVal, i16MagicModVal, i16StatusModVal)
//   Upgrade EXP           the same records' i10ExpRate1 / 2 (the experience their levels take)
//   Weapon Passives       weapons' sAbility (with its help text): traded among each character's weapons
//   Accessory Effects     what an accessory does (sAbility, sAbility2 -- its name for a stat --, sAbility3, help,
//                         u8StatusModKind0 / 1, u4StatusModType, u16UnkVal5, i16StatusModVal): traded between accessory
//                         families (acc_NNN_*) of as many tiers, tier for tier, so an upgrade still upgrades it
//   Synthesis Groups      item.wdb u6Genre of the accessories (their synthesis group): traded among them
//   Music                 sound/pack/8000/.../music_*.scd (each one stream, alike): the tracks traded (filelist entries
//                         pointed at another track's data); the fanfare, results and game-over jingles stay
// Not changed: which roles a character has and when the Crystarium grows (story scripts), and new enemies in an area
// (its field loads only its own enemies' models).
package launcher

import "core:fmt"
import "core:math"
import "core:os"
import "core:path/filepath"
import "core:slice"
import "core:strconv"
import "core:strings"
import "core:time"

// (the results' version: part of mods.odin's key -- a changed algorithm makes the tables again)
RANDO_VERSION :: 2

Rando_Feat :: struct {
	key:   string, // (the settings line's)
	name:  string,
	modes: []string, // (none: on or off)
	tip:   string,
}
RF_CRYS_STATS :: 0
RF_CRYS_ABIL :: 1
RF_CRYS_NODES :: 2
RF_CP :: 3
RF_EN_HP :: 4
RF_EN_STR :: 5
RF_EN_MAG :: 6
RF_STAGGER :: 7
RF_ELEM :: 8
RF_PHYS :: 9
RF_DEBUFF :: 10
RF_DROPS :: 11
RF_SHROUDS :: 12
RF_ENCOUNTERS :: 13
RF_TREASURE :: 14
RF_SHOP_ITEMS :: 15
RF_SHOP_PASSES :: 16
RF_PRICES :: 17
RF_EQUIP :: 18
RF_EXP :: 19
RF_WPASSIVE :: 20
RF_ACC :: 21
RF_SYNTH :: 22
RF_MUSIC :: 23
RF_N :: 24
RANDO_FEATS := [RF_N]Rando_Feat {
	{"stats", "Crystarium Stats:", nil, "The HP, Strength and Magic nodes trade places within each Crystarium stage"},
	{"abilities", "Crystarium Abilities:", nil, "Each role's abilities move to other nodes of that role: earlier or later"},
	{"nodes", "ATB & Accessory Nodes:", nil, "The ATB segment and accessory slot nodes move to a stat node of the same role, a stage earlier or later at most"},
	{"cp", "CP Costs:", {"±25%", "±50%"}, "Each Crystarium node's CP cost changed by up to this much"},
	{"enemyhp", "Enemy HP:", {"±10%", "±25%", "±50%"}, "Each enemy's HP changed by up to this much"},
	{"enemystr", "Enemy Strength:", {"±10%", "±25%", "±50%"}, "Each enemy's Strength changed by up to this much"},
	{"enemymag", "Enemy Magic:", {"±10%", "±25%", "±50%"}, "Each enemy's Magic changed by up to this much"},
	{"stagger", "Stagger & Chain:", {"±10%", "±25%", "±50%"}, "How far each enemy's chain gauge must go to stagger, and how much its chain resists"},
	{"elements", "Elemental Resistances:", {"Shuffle", "Random"}, "Shuffle: an enemy's own weaknesses and resistances move to other elements; Random: drawn anew (one element always hurts)"},
	{"physmag", "Physical & Magic Resistance:", {"Shuffle", "Random"}, "Shuffle: an enemy's physical and magic resistances trade places; Random: drawn anew (never immune to both)"},
	{"debuffs", "Debuff Resistances:", {"Shuffle", "Random"}, "Resistances to Deprotect, Deshell, Poison, Slow, Imperil, Curse, Pain, Daze, Defaith, Debrave, Dispel and Death (an immunity to Death stays)"},
	{"drops", "Enemy Drops:", nil, "The common and rare items enemies drop, traded among the enemies"},
	{"shrouds", "Battle Shrouds:", nil, "The shroud a battle can leave behind, traded among the battles"},
	{"encounters", "Encounters:", nil, "A battle may come with another formation of its area (its own kinds of enemies only; not bosses, missions or chapters 1 and 2)"},
	{"treasures", "Treasures:", {"Contents", "Contents & Amounts"}, "What the treasure spheres and Cie'th Stone missions give, traded among them (key items stay); & Amounts: how many too"},
	{"shopitems", "Shop Items:", nil, "What each shop sells: every item it sells becomes another shop item"},
	{"shoppasses", "Shop Passes:", nil, "Which pass opens which shop"},
	{"prices", "Prices:", {"±25%", "±50%"}, "Buying and selling prices changed by up to this much"},
	{"equipment", "Equipment Stats:", {"±10%", "±25%", "±50%"}, "Weapons' Strength and Magic, accessories' bonuses, and their growth per level"},
	{"exp", "Upgrade EXP:", {"±25%", "±50%"}, "The experience weapons and accessories need to level up"},
	{"wpassives", "Weapon Passives:", nil, "The weapons' special abilities, traded among each character's weapons"},
	{"accessories", "Accessory Effects:", nil, "What each accessory does, traded between accessory families (upgrades keep the effect)"},
	{"synthesis", "Synthesis Groups:", nil, "Which synthesis group each accessory belongs to (synthesized abilities)"},
	{"music", "Music:", nil, "The game's music tracks traded among the scenes (the fanfare and jingles stay)"},
}
// (the mode dropdowns' ids: lasting strings -- widgets keep the open one's from frame to frame)
RANDO_DD_IDS := [RF_N]string {
	"rando_m0",
	"rando_m1",
	"rando_m2",
	"rando_m3",
	"rando_m4",
	"rando_m5",
	"rando_m6",
	"rando_m7",
	"rando_m8",
	"rando_m9",
	"rando_m10",
	"rando_m11",
	"rando_m12",
	"rando_m13",
	"rando_m14",
	"rando_m15",
	"rando_m16",
	"rando_m17",
	"rando_m18",
	"rando_m19",
	"rando_m20",
	"rando_m21",
	"rando_m22",
	"rando_m23",
}
// presets: per feature 0 off, else on with mode - 1
RANDO_PRESET_NAMES :: [4]string{"Custom", "Light", "Standard", "Chaos"}
RANDO_PRESETS := [4][RF_N]u8 {
	{},
	//stats abil nodes cp enhp enstr enmag stag elem phys debuf drops shroud enc treas shopi shopp price equip exp wpas acc synth music
	{1, 0, 0, 1, 1, 1, 1, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0, 0, 1},
	{1, 1, 0, 1, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 1, 1, 1, 1, 1},
	{1, 1, 1, 2, 3, 3, 3, 3, 2, 2, 2, 1, 1, 1, 2, 1, 1, 2, 3, 2, 1, 1, 1, 1},
}
rando_on_f :: proc(s: Settings, f: int) -> bool {return s.rando_on && s.rando_feat[f]}
rando_mode_of :: proc(s: Settings, f: int) -> int {return clamp(int(s.rando_mode[f]), 0, max(0, len(RANDO_FEATS[f].modes) - 1))}
rando_preset :: proc(s: Settings) -> int {
	for p, k in RANDO_PRESETS {
		if k == 0 {continue}
		same := true
		for f in 0 ..< RF_N {
			on := p[f] != 0
			if s.rando_feat[f] != on || (on && len(RANDO_FEATS[f].modes) > 0 && rando_mode_of(s, f) != int(p[f]) - 1) {same = false; break}
		}
		if same {return k}
	}
	return 0
}
rando_apply_preset :: proc(k: int) {
	if k <= 0 || k >= len(RANDO_PRESETS) {return}
	for f in 0 ..< RF_N {
		v := RANDO_PRESETS[k][f]
		settings.rando_feat[f] = v != 0
		if v != 0 {settings.rando_mode[f] = v - 1}
	}
}
rando_any :: proc(s: Settings) -> bool {
	if !s.rando_on {return false}
	for v in s.rando_feat {if v {return true}}
	return false
}
// the variance of a "±N%" mode (0: none)
rando_range :: proc(s: Settings, f: int) -> f64 {
	if !rando_on_f(s, f) || len(RANDO_FEATS[f].modes) == 0 {return 0}
	c := RANDO_FEATS[f].modes[rando_mode_of(s, f)]
	c = strings.trim_suffix(strings.trim_prefix(c, "±"), "%")
	n, ok := strconv.parse_int(c)
	return ok ? f64(n) / 100 : 0
}
// the settings line's value: "ON SEED key=v,..." -- v the mode + 1, negative while off (its mode kept)
rando_text :: proc(s: Settings) -> string {
	b := strings.builder_make(context.temp_allocator)
	fmt.sbprintf(&b, "%d %08X ", s.rando_on ? 1 : 0, s.rando_seed)
	for f, i in RANDO_FEATS {
		m := int(s.rando_mode[i]) + 1
		fmt.sbprintf(&b, "%s%s=%d", i > 0 ? "," : "", f.key, s.rando_feat[i] ? m : -m)
	}
	return strings.to_string(b)
}
rando_parse :: proc(v: string) {
	settings.rando_feat, settings.rando_mode, settings.rando_on, settings.rando_seed = {}, {}, false, 0
	parts := strings.fields(v, context.temp_allocator)
	if len(parts) != 3 {return}
	settings.rando_on = parts[0] == "1"
	if n, ok := strconv.parse_u64(parts[1], 16); ok {settings.rando_seed = u32(n)}
	items := strings.split(parts[2], ",", context.temp_allocator)
	if !strings.contains(parts[2], "=") { 	// (the first version's: 12 choices by place, 0 off)
		OLD :: [12]int{RF_CRYS_STATS, RF_CP, RF_EN_HP, RF_ELEM, RF_DEBUFF, RF_DROPS, RF_TREASURE, RF_SHOP_ITEMS, RF_SHOP_PASSES, RF_PRICES, RF_EQUIP, RF_WPASSIVE}
		old := OLD
		for p, i in items {
			if i >= len(old) {break}
			n, ok := strconv.parse_int(p)
			if !ok || n <= 0 {continue}
			f := old[i]
			settings.rando_feat[f] = true
			if len(RANDO_FEATS[f].modes) > 0 {settings.rando_mode[f] = u8(clamp(n - 1, 0, len(RANDO_FEATS[f].modes) - 1))}
			if i == 0 && n == 2 {settings.rando_feat[RF_CRYS_ABIL] = true}
		}
		rando_enemy_split()
		return
	}
	for p in items {
		k, _, val := strings.partition(p, "=")
		n, ok := strconv.parse_int(val)
		if !ok || n == 0 {continue}
		if k == "enemy" { 	// (before 12-07: one Enemy Stats choice for HP, Strength and Magic)
			settings.rando_feat[RF_EN_HP] = n > 0
			settings.rando_mode[RF_EN_HP] = u8(clamp(abs(n) - 1, 0, len(RANDO_FEATS[RF_EN_HP].modes) - 1))
			rando_enemy_split()
			continue
		}
		for f, i in RANDO_FEATS {
			if f.key != k {continue}
			settings.rando_feat[i] = n > 0
			settings.rando_mode[i] = u8(clamp(abs(n) - 1, 0, max(0, len(f.modes) - 1)))
		}
	}
}
// (an old settings line's one Enemy Stats choice, in RF_EN_HP: Strength and Magic the same)
rando_enemy_split :: proc() {
	for f in ([2]int{RF_EN_STR, RF_EN_MAG}) {settings.rando_feat[f], settings.rando_mode[f] = settings.rando_feat[RF_EN_HP], settings.rando_mode[RF_EN_HP]}
}
// a seed from the clock (any one is fine: it is only shown and shared)
rando_new_seed :: proc() -> u32 {
	r := Rng{u64(time.to_unix_nanoseconds(time.now())) ~ 0x9e3779b97f4a7c15}
	for {if s := u32(rng_next(&r)); s != 0 {return s}}
}
// a seed as typed or pasted: 1 to 8 hex digits (spaces and a leading # or 0x ignored)
rando_seed_parse :: proc(s: string) -> (seed: u32, ok: bool) {
	t := strings.trim_space(s)
	t = strings.trim_prefix(t, "#")
	t = strings.trim_prefix(strings.trim_prefix(t, "0x"), "0X")
	if len(t) == 0 || len(t) > 8 {return}
	n, nok := strconv.parse_u64(t, 16)
	if !nok || n == 0 {return}
	return u32(n), true
}

// ---- random numbers: splitmix64, a stream per (seed, what) so each feature's result stands on its own
Rng :: struct {s: u64}
rng_next :: proc(r: ^Rng) -> u64 {
	r.s += 0x9e3779b97f4a7c15
	z := r.s
	z = (z ~ (z >> 30)) * 0xbf58476d1ce4e5b9
	z = (z ~ (z >> 27)) * 0x94d049bb133111eb
	return z ~ (z >> 31)
}
rng_for :: proc(seed: u32, what: string) -> Rng {
	h: u64 = 0xcbf29ce484222325 // (FNV-1a of what, with the seed)
	for c in transmute([]u8)what {h = (h ~ u64(c)) * 0x100000001b3}
	r := Rng{h ~ u64(seed) * 0xd1b54a32d192ed03}
	_ = rng_next(&r)
	return r
}
rng_below :: proc(r: ^Rng, n: int) -> int {return n <= 1 ? 0 : int(rng_next(r) % u64(n))}
rng_unit :: proc(r: ^Rng) -> f64 {return f64(rng_next(r) >> 11) / f64(u64(1) << 53)} // [0, 1)
rng_factor :: proc(r: ^Rng, v: f64) -> f64 {return 1 + (2 * rng_unit(r) - 1) * v} // [1 - v, 1 + v)
factor_of :: proc(u, v: f64) -> f64 {return 1 + (2 * u - 1) * v} // (rng_factor's, from a drawn rng_unit)
rng_shuffle :: proc(r: ^Rng, a: []$T) {for i := len(a) - 1; i > 0; i -= 1 {j := rng_below(r, i + 1); a[i], a[j] = a[j], a[i]}}
rng_weighted :: proc(r: ^Rng, w: []int) -> int {
	t := 0
	for x in w {t += x}
	x := rng_below(r, t)
	for v, j in w {if x < v {return j}; x -= v}
	return 0
}
scale_u :: proc(v: u32, f: f64, lo: u32 = 1) -> u32 {return v == 0 ? 0 : max(lo, u32(math.round(f64(v) * f)))}
rb16 :: proc(d: []u8, o: int) -> u32 {return u32(d[o]) << 8 | u32(d[o + 1])}
wb16 :: proc(d: []u8, o: int, v: u32) {d[o] = u8(v >> 8); d[o + 1] = u8(v)}

// ---- the tables
Wpd :: struct {
	d:    []u8,
	recs: [dynamic]Wpd_Rec,
	str:  []u8, // (!!string)
	stl:  []u32, // (!!strtypelist: each word's kind)
}
Wpd_Rec :: struct {
	name:      string,
	off, size: int,
}
wpd_open :: proc(d: []u8) -> (w: Wpd, ok: bool) {
	if len(d) < 16 || string(d[:3]) != "WPD" {return}
	n := int(be32(d, 4))
	if n > (len(d) - 16) / 32 {return}
	w.d = d
	w.recs = make([dynamic]Wpd_Rec, context.temp_allocator)
	for i in 0 ..< n {
		e := d[16 + 32 * i:][:32]
		l := 0
		for l < 16 && e[l] != 0 {l += 1}
		off, size := int(be32(e, 16)), int(be32(e, 20))
		if off > len(d) || size > len(d) - off {return}
		name := string(e[:l])
		switch name {
		case "!!string": w.str = d[off:][:size]
		case "!!strtypelist":
			w.stl = make([]u32, size / 4, context.temp_allocator)
			for k in 0 ..< size / 4 {w.stl[k] = be32(d, off + 4 * k)}
		}
		if !strings.has_prefix(name, "!") {append(&w.recs, Wpd_Rec{name, off, size})}
	}
	return w, len(w.stl) > 0
}
wpd_str :: proc(w: ^Wpd, off: u32) -> string {
	if int(off) >= len(w.str) {return ""}
	s := w.str[off:]
	l := 0
	for l < len(s) && s[l] != 0 {l += 1}
	return string(s[:l])
}
// a record's word k (0 when the record is shorter)
wpd_word :: proc(w: ^Wpd, r: Wpd_Rec, k: int) -> u32 {return 4 * k + 4 <= r.size ? be32(w.d, r.off + 4 * k) : 0}
// a field's place: which word of the record, its lowest bit and width
Fld :: struct {word, bit, width: int, ok: bool}
// the field named, from the table's field list (all its fields in order: a name's first letter its kind -- s string,
// f float, u / i number --, the digits after it its width in bits when packed, none: a word of its own)
wpd_field :: proc(w: ^Wpd, fields: []string, name: string) -> (f: Fld) {
	width :: proc(n: string) -> int {
		k := 1
		for k < len(n) && n[k] >= '0' && n[k] <= '9' {k += 1}
		if k == 1 {return 32}
		v, _ := strconv.parse_int(n[1:k])
		return clamp(v, 1, 32)
	}
	fi := 0
	for kind, word in w.stl {
		if fi >= len(fields) {break}
		if kind != 0 {
			if fields[fi] == name {return {word, 0, 32, true}}
			fi += 1
			continue
		}
		bit := 0
		for fi < len(fields) {
			n := width(fields[fi])
			if bit + n > 32 {break}
			if fields[fi] == name {return {word, bit, n, true}}
			bit += n
			fi += 1
			if bit == 32 {break}
		}
	}
	return
}
fld_get :: proc(w: ^Wpd, r: Wpd_Rec, f: Fld) -> u32 {
	if !f.ok || 4 * f.word + 4 > r.size {return 0}
	v := be32(w.d, r.off + 4 * f.word) >> uint(f.bit)
	return f.width >= 32 ? v : v & (u32(1) << uint(f.width) - 1)
}
fld_get_signed :: proc(w: ^Wpd, r: Wpd_Rec, f: Fld) -> i32 {
	v := fld_get(w, r, f)
	if f.width < 32 && v >> uint(f.width - 1) != 0 {return i32(v) - i32(u32(1) << uint(f.width))}
	return i32(v)
}
fld_set :: proc(w: ^Wpd, r: Wpd_Rec, f: Fld, v: u32) {
	if !f.ok || 4 * f.word + 4 > r.size {return}
	at := r.off + 4 * f.word
	mask: u32 = f.width >= 32 ? 0xffffffff : (u32(1) << uint(f.width) - 1) << uint(f.bit)
	put_be32(w.d, at, (be32(w.d, at) &~ mask) | (v << uint(f.bit) & mask))
}
fld_max :: proc(f: Fld) -> u32 {return f.width >= 32 ? 0xffffffff : u32(1) << uint(f.width) - 1}

// the tables' field lists (all of a table's fields up to the last one used: they give its place)
CRYSTAL_FIELDS :: []string{"uCPCost", "sAbilityID", "u4Role", "u4CrystalStage", "u8NodeType", "u16NodeVal"}
TREASURE_FIELDS :: []string{"sItemResourceId", "iItemCount", "sNextTreasureBoxResourceId"}
ITEM_FIELDS :: []string{"sItemNameStringId", "sHelpStringId", "sScriptId", "uPurchasePrice", "uSellPrice", "u8MenuIcon", "u8ItemCategory", "i16ScriptArg0", "i16ScriptArg1", "u1IsUseBattleMenu", "u1IsUseMenu", "u1IsDisposable", "u1IsSellable", "u5Rank", "u6Genre", "u1IsIgnoreGenre", "u16SortAllByKCategory", "u16SortCategoryByCategory", "u16Experience", "i8Mulitplier", "u1IsUseItemChange"}
WEAPON_FIELDS :: []string {
	"sWeaponCharaSpecId", "sWeaponCharaSpecId2", "sAbility", "sAbility2", "sAbility3", "sUpgradeAbility", "sAbilityHelpStringId",
	"uBuyPriceIncrement", "uSellPriceIncrement", "sDisasItem1", "sDisasItem2", "sDisasItem3", "sDisasItem4", "sDisasItem5",
	"u8UnkVal1", "u8UnkVal2", "u2UnkVal3", "u7MaxLvl", "u4UnkVal4", "u1IsLightningUse", "u1IsSazzUse", "u1IsSnowUse",
	"i10ExpRate1", "i10ExpRate2", "i10ExpRate3", "u1IsVaniraUse", "u1IsHopeUse", "u8StatusModKind0", "u8StatusModKind1",
	"u4StatusModType", "u1IsFangUse", "u1UnkBool1", "u16UnkVal5", "i16StatusModVal", "u16UnkVal6", "i16AttackModVal",
	"u16UnkVal7", "i16MagicModVal",
}
MISSION_FIELDS :: []string{"sMissionTitleStringId", "sMissionExplanationStringId", "sMissionTargetStringId", "sMissionPosStringId", "sMissionMarkPosStringId", "sPosMarkerName", "sTreasureBoxId0", "sTreasureBoxId1", "sTreasureBoxId2", "sCharasetId0", "sCharasetId1", "sCharasetId2", "sCharasetId3", "sCharaspecId0", "sCharaspecId1", "sCharaspecId2", "sCharaspecId3", "sCharaspecId4", "sAreaActivationName", "iBattleSceneNum"}
SHOP_ITEMS :: 32

// the tables the randomizer changes, for these settings (filelist paths)
rando_wants :: proc(s: Settings, path: string) -> bool {
	if !rando_any(s) {return false}
	on :: proc(s: Settings, fs: ..int) -> bool {for f in fs {if rando_on_f(s, f) {return true}}; return false}
	switch {
	case strings.has_prefix(path, "db/crystal/crystal_") && strings.has_suffix(path, ".wdb"): return on(s, RF_CRYS_STATS, RF_CRYS_ABIL, RF_CRYS_NODES, RF_CP)
	case path == "db/resident/bt_chara_spec.wdb": return on(s, RF_EN_HP, RF_EN_STR, RF_EN_MAG, RF_STAGGER, RF_ELEM, RF_PHYS, RF_DEBUFF, RF_DROPS)
	case path == "db/resident/bt_scene.wdb": return on(s, RF_SHROUDS)
	case path == "db/resident/treasurebox.wdb": return on(s, RF_TREASURE)
	case path == "db/resident/shop.wdb": return on(s, RF_SHOP_ITEMS, RF_SHOP_PASSES)
	case path == "db/resident/item.wdb": return on(s, RF_PRICES, RF_SYNTH)
	case path == "db/resident/item_weapon.wdb": return on(s, RF_EQUIP, RF_EXP, RF_WPASSIVE, RF_ACC)
	}
	return false
}
// any filelist entry pointed at another's data (mods_apply asks rando_remaps then)
rando_wants_remaps :: proc(s: Settings) -> bool {return rando_on_f(s, RF_ENCOUNTERS) || rando_on_f(s, RF_MUSIC)}

// one table changed in place (d: as the archive holds it, unpacked); log: what was done, spoil: the spoiler log.
// false: not a table this launcher reads (left as it is)
rando_table :: proc(s: Settings, path: string, d: []u8, log, spoil: ^strings.Builder) -> bool {
	w, ok := wpd_open(d)
	if !ok {return false}
	switch {
	case strings.has_prefix(path, "db/crystal/"): rando_crystal(&w, s, path, log)
	case path == "db/resident/bt_chara_spec.wdb": rando_enemies(&w, s, log, spoil)
	case path == "db/resident/bt_scene.wdb": rando_shrouds(&w, s, log, spoil)
	case path == "db/resident/treasurebox.wdb": rando_treasures(&w, s, log, spoil)
	case path == "db/resident/shop.wdb": rando_shops(&w, s, log, spoil)
	case path == "db/resident/item.wdb": rando_items(&w, s, log, spoil)
	case path == "db/resident/item_weapon.wdb": rando_equipment(&w, s, log, spoil)
	}
	return true
}

rando_crystal :: proc(w: ^Wpd, s: Settings, path: string, log: ^strings.Builder) {
	f_cp := wpd_field(w, CRYSTAL_FIELDS, "uCPCost")
	f_ab := wpd_field(w, CRYSTAL_FIELDS, "sAbilityID")
	f_role := wpd_field(w, CRYSTAL_FIELDS, "u4Role")
	f_stage := wpd_field(w, CRYSTAL_FIELDS, "u4CrystalStage")
	f_type := wpd_field(w, CRYSTAL_FIELDS, "u8NodeType")
	f_val := wpd_field(w, CRYSTAL_FIELDS, "u16NodeVal")
	if !(f_cp.ok && f_ab.ok && f_role.ok && f_stage.ok && f_type.ok && f_val.ok) {fmt.sbprintf(log, "Randomizer: %s: fields not found, left as it is\n", path); return}
	name := filepath.stem(path)
	seed := s.rando_seed
	moved, nodes, abil := 0, 0, 0
	is_stat :: proc(t: u32) -> bool {return t >= 1 && t <= 3}
	if rando_on_f(s, RF_CRYS_NODES) { 	// ATB / slot nodes trade places with a stat node of their role, a stage away at most
		used := make([]bool, len(w.recs), context.temp_allocator)
		rng := rng_for(seed, fmt.tprintf("%s nodes", name))
		for rec, i in w.recs {
			t := fld_get(w, rec, f_type)
			if (t != 4 && t != 5) || fld_get(w, rec, f_cp) == 0 || used[i] {continue}
			role, stage := fld_get(w, rec, f_role), i64(fld_get(w, rec, f_stage))
			cand := make([dynamic]int, context.temp_allocator)
			for r2, j in w.recs {
				if used[j] || j == i || !is_stat(fld_get(w, r2, f_type)) || fld_get(w, r2, f_cp) == 0 || fld_get(w, r2, f_role) != role {continue}
				if abs(i64(fld_get(w, r2, f_stage)) - stage) <= 1 {append(&cand, j)}
			}
			if len(cand) == 0 {continue}
			j := cand[rng_below(&rng, len(cand))]
			r2 := w.recs[j]
			t2, v2, v := fld_get(w, r2, f_type), fld_get(w, r2, f_val), fld_get(w, rec, f_val)
			fld_set(w, r2, f_type, t); fld_set(w, r2, f_val, v)
			fld_set(w, rec, f_type, t2); fld_set(w, rec, f_val, v2)
			used[i], used[j] = true, true
			nodes += 1
		}
	}
	if rando_on_f(s, RF_CRYS_STATS) { 	// the stat nodes' bonuses, within each stage
		for stage in u32(1) ..= 15 {
			idx := make([dynamic]int, context.temp_allocator)
			for rec, i in w.recs {
				if is_stat(fld_get(w, rec, f_type)) && fld_get(w, rec, f_cp) != 0 && fld_get(w, rec, f_stage) == stage {append(&idx, i)}
			}
			Stat :: struct {t, v: u32}
			vals := make([]Stat, len(idx), context.temp_allocator)
			for i, k in idx {vals[k] = {fld_get(w, w.recs[i], f_type), fld_get(w, w.recs[i], f_val)}}
			rng := rng_for(seed, fmt.tprintf("%s stats %d", name, stage))
			rng_shuffle(&rng, vals)
			for i, k in idx {fld_set(w, w.recs[i], f_type, vals[k].t); fld_set(w, w.recs[i], f_val, vals[k].v)}
			moved += len(idx)
		}
	}
	if rando_on_f(s, RF_CRYS_ABIL) { 	// the abilities, within each role
		for role in u32(1) ..= 6 {
			idx := make([dynamic]int, context.temp_allocator)
			for rec, i in w.recs {
				if fld_get(w, rec, f_type) == 6 && fld_get(w, rec, f_cp) != 0 && fld_get(w, rec, f_role) == role && fld_get(w, rec, f_ab) != 0 {append(&idx, i)}
			}
			abs_ := make([]u32, len(idx), context.temp_allocator)
			for i, k in idx {abs_[k] = fld_get(w, w.recs[i], f_ab)}
			rng := rng_for(seed, fmt.tprintf("%s abilities %d", name, role))
			rng_shuffle(&rng, abs_)
			for i, k in idx {fld_set(w, w.recs[i], f_ab, abs_[k])}
			abil += len(idx)
		}
	}
	costs := 0
	if cp := rando_range(s, RF_CP); cp > 0 {
		rng := rng_for(seed, fmt.tprintf("%s cp", name))
		for rec in w.recs {
			c := fld_get(w, rec, f_cp)
			if c == 0 {continue}
			fld_set(w, rec, f_cp, min(scale_u(c, rng_factor(&rng, cp)), fld_max(f_cp)))
			costs += 1
		}
	}
	fmt.sbprintf(log, "Randomizer: %s: %d stat nodes, %d ATB / slot nodes, %d abilities moved, %d costs changed\n", name, moved, nodes, abil, costs)
}

// the enemies' fields by byte offset (bt_chara_spec's records are 360 bytes; see the top)
EN_HP :: 0x10
EN_CHAIN :: 0x24
EN_DROP :: 0xf0 // (common; rare at + 4)
EN_PHYS :: 0x100
EN_MAG :: 0x10c
EN_STR :: 0x10e
EN_STAGGER :: 0x126
EN_ELEM := [6][2]int{{0x128, 4}, {0x12f, 0}, {0x12f, 4}, {0x12e, 0}, {0x12e, 4}, {0x12d, 0}} // (byte, shift: fire, ice, thunder, water, wind, earth)
EN_DEATH :: 0x13c
EN_DEBUFF := [12]int{0x130, 0x131, 0x132, 0x133, 0x134, 0x136, 0x137, 0x13b, 0x13e, 0x13f, 0x140, EN_DEATH}
EN_SIZE :: 0x164

rando_enemies :: proc(w: ^Wpd, s: Settings, log, spoil: ^strings.Builder) {
	enemies := make([dynamic]Wpd_Rec, context.temp_allocator)
	for rec in w.recs {if strings.has_prefix(rec.name, "m") && rec.size >= EN_SIZE {append(&enemies, rec)}}
	d := w.d
	seed := s.rando_seed
	hp, str, mag, stag := rando_range(s, RF_EN_HP), rando_range(s, RF_EN_STR), rando_range(s, RF_EN_MAG), rando_range(s, RF_STAGGER)
	elem, phys, deb := rando_on_f(s, RF_ELEM), rando_on_f(s, RF_PHYS), rando_on_f(s, RF_DEBUFF)
	n_stats, n_stag, n_elem, n_phys, n_deb := 0, 0, 0, 0, 0
	for e in enemies {
		o := e.off
		if (hp > 0 || str > 0 || mag > 0) && be32(d, o + EN_HP) > 100 {
			// (each its own range; the three draws always made, in this order, so one stat's result never depends on
			// the others' choices -- and all three alike give the single Enemy Stats choice's old results)
			rng := rng_for(seed, fmt.tprintf("enemy stats %s", e.name))
			uh, us, um := rng_unit(&rng), rng_unit(&rng), rng_unit(&rng)
			if hp > 0 {put_be32(d, o + EN_HP, scale_u(be32(d, o + EN_HP), factor_of(uh, hp)))}
			if str > 0 {wb16(d, o + EN_STR, min(0xffff, scale_u(rb16(d, o + EN_STR), factor_of(us, str), 0)))}
			if mag > 0 {wb16(d, o + EN_MAG, min(0xffff, scale_u(rb16(d, o + EN_MAG), factor_of(um, mag), 0)))}
			n_stats += 1
		}
		if stag > 0 {
			rng := rng_for(seed, fmt.tprintf("enemy stagger %s", e.name))
			sp, ch := rb16(d, o + EN_STAGGER), be32(d, o + EN_CHAIN)
			f1, f2 := rng_factor(&rng, stag), rng_factor(&rng, stag)
			if sp > 100 && sp < 999 {wb16(d, o + EN_STAGGER, clamp(u32(math.round(f64(sp) * f1)), 101, 998))}
			if ch > 0 && ch < 100 {put_be32(d, o + EN_CHAIN, clamp(u32(math.round(f64(ch) * f2)), 1, 99))}
			n_stag += 1
		}
		if elem {
			cur: [6]u32
			all_immune := true
			for el, k in EN_ELEM {cur[k] = u32(d[o + el[0]] >> uint(el[1])) & 15; if cur[k] < 4 {all_immune = false}}
			if !all_immune {
				rng := rng_for(seed, fmt.tprintf("enemy elements %s", e.name))
				if rando_mode_of(s, RF_ELEM) == 0 {
					rng_shuffle(&rng, cur[:])
				} else {
					W := []int{45, 20, 15, 10, 6, 4} // (normal, weak, halved, resistant, immune, absorbs)
					hurts := false
					for k in 0 ..< 6 {cur[k] = u32(rng_weighted(&rng, W)); if cur[k] <= 3 {hurts = true}}
					if !hurts {cur[rng_below(&rng, 6)] = 0}
				}
				for el, k in EN_ELEM {d[o + el[0]] = (d[o + el[0]] &~ (15 << uint(el[1]))) | u8(cur[k] << uint(el[1]))}
				n_elem += 1
			}
		}
		if phys {
			p, m := u32(d[o + EN_PHYS] >> 3) & 7, u32(d[o + 0x128]) & 15
			if p <= 4 && m <= 5 && !(p >= 4 && m >= 4) {
				rng := rng_for(seed, fmt.tprintf("enemy physmag %s", e.name))
				if rando_mode_of(s, RF_PHYS) == 0 {
					if m <= 4 && rng_below(&rng, 2) == 1 {p, m = m, p}
				} else {
					W := []int{50, 15, 15, 12, 8} // (normal, weak, halved, resistant, immune)
					p, m = u32(rng_weighted(&rng, W)), u32(rng_weighted(&rng, W))
					if p >= 4 && m >= 4 {if rng_below(&rng, 2) == 0 {p = 0} else {m = 0}}
				}
				d[o + EN_PHYS] = (d[o + EN_PHYS] &~ 0x38) | u8(p << 3)
				d[o + 0x128] = (d[o + 0x128] &~ 15) | u8(m)
				n_phys += 1
			}
		}
		if deb {
			rng := rng_for(seed, fmt.tprintf("enemy debuffs %s", e.name))
			at := make([dynamic]int, context.temp_allocator)
			for a in EN_DEBUFF {if a != EN_DEATH || d[o + a] < 100 {append(&at, a)}} // (immune to Death: stays)
			vals := make([]u8, len(at), context.temp_allocator)
			for a, k in at {vals[k] = d[o + a]}
			if rando_mode_of(s, RF_DEBUFF) == 0 {
				rng_shuffle(&rng, vals)
			} else {
				for k in 0 ..< len(vals) {vals[k] = rng_below(&rng, 10) < 3 ? 0 : u8(10 * (1 + rng_below(&rng, 10)))}
			}
			if d[o + EN_DEATH] < 100 && len(vals) > 0 { 	// (Death -- the last value -- never made immune: an immunity elsewhere trades with it)
				last := len(vals) - 1
				if vals[last] >= 100 {
					for k in 0 ..< last {if vals[k] < 100 {vals[k], vals[last] = vals[last], vals[k]; break}}
					vals[last] = min(vals[last], 90)
				}
			}
			for a, k in at {d[o + a] = vals[k]}
			n_deb += 1
		}
	}
	n_drops := 0
	if rando_on_f(s, RF_DROPS) {
		for kind in 0 ..< 2 {
			idx := make([dynamic]int, context.temp_allocator)
			for e, i in enemies { 	// (key items stay: an enemy may give one -- m012 key_ctool)
				if it := wpd_str(w, be32(d, e.off + EN_DROP + 4 * kind)); it != "" && !strings.has_prefix(it, "key_") {append(&idx, i)}
			}
			vals := make([]u32, len(idx), context.temp_allocator)
			for i, k in idx {vals[k] = be32(d, enemies[i].off + EN_DROP + 4 * kind)}
			rng := rng_for(seed, kind == 0 ? "enemy drops common" : "enemy drops rare")
			rng_shuffle(&rng, vals)
			for i, k in idx {put_be32(d, enemies[i].off + EN_DROP + 4 * kind, vals[k])}
			n_drops += len(idx)
		}
		fmt.sbprintf(spoil, "\n== Enemy drops (enemy: common / rare)\n")
		for e in enemies {
			c, rr := wpd_str(w, be32(d, e.off + EN_DROP)), wpd_str(w, be32(d, e.off + EN_DROP + 4))
			if c != "" || rr != "" {fmt.sbprintf(spoil, "%s: %s / %s\n", e.name, c, rr)}
		}
	}
	if elem || phys {
		fmt.sbprintf(spoil, "\n== Enemy resistances (0 normal, 1 weak, 2 halved, 3 resistant, 4 immune, 5 absorbs: fire ice thunder water wind earth | physical magic)\n")
		for e in enemies {
			fmt.sbprintf(spoil, "%s:", e.name)
			for el in EN_ELEM {fmt.sbprintf(spoil, " %d", (d[e.off + el[0]] >> uint(el[1])) & 15)}
			fmt.sbprintf(spoil, " | %d %d\n", (d[e.off + EN_PHYS] >> 3) & 7, d[e.off + 0x128] & 15)
		}
	}
	fmt.sbprintf(log, "Randomizer: enemies: %d stats, %d stagger, %d elements, %d physical / magic, %d debuffs, %d drops changed\n", n_stats, n_stag, n_elem, n_phys, n_deb, n_drops)
}

// bt_scene's words (its records: the battles, btscNNNNN -- the field names are not known; see the top)
BS_ARENA :: 3 // (and 4: the battle maps)
BS_SHROUD :: 13

rando_shrouds :: proc(w: ^Wpd, s: Settings, log, spoil: ^strings.Builder) {
	idx := make([dynamic]int, context.temp_allocator)
	for rec, i in w.recs {
		if !strings.has_prefix(rec.name, "btsc") || 4 * BS_SHROUD + 4 > rec.size {continue}
		// (only the shrouds: the word also holds the fixed rewards of story battles -- Eidoliths, passes, weapons)
		if it := wpd_str(w, wpd_word(w, rec, BS_SHROUD)); strings.has_prefix(it, "it_") && strings.has_suffix(it, "smoke") {append(&idx, i)}
	}
	vals := make([]u32, len(idx), context.temp_allocator)
	for i, k in idx {vals[k] = wpd_word(w, w.recs[i], BS_SHROUD)}
	rng := rng_for(s.rando_seed, "battle shrouds")
	rng_shuffle(&rng, vals)
	fmt.sbprintf(spoil, "\n== Battle shrouds (battle: item)\n")
	for i, k in idx {
		put_be32(w.d, w.recs[i].off + 4 * BS_SHROUD, vals[k])
		fmt.sbprintf(spoil, "%s: %s\n", w.recs[i].name, wpd_str(w, vals[k]))
	}
	fmt.sbprintf(log, "Randomizer: %d battle shrouds traded\n", len(idx))
}

rando_treasures :: proc(w: ^Wpd, s: Settings, log, spoil: ^strings.Builder) {
	f_item := wpd_field(w, TREASURE_FIELDS, "sItemResourceId")
	f_count := wpd_field(w, TREASURE_FIELDS, "iItemCount")
	f_next := wpd_field(w, TREASURE_FIELDS, "sNextTreasureBoxResourceId")
	if !(f_item.ok && f_count.ok && f_next.ok) {fmt.sbprintf(log, "Randomizer: treasurebox: fields not found, left as it is\n"); return}
	// (a box another one leads to, or that leads to one, stays: chained boxes are the story's)
	led := make(map[string]bool, allocator = context.temp_allocator)
	for rec in w.recs {if n := wpd_str(w, fld_get(w, rec, f_next)); n != "" {led[n] = true}}
	idx := make([dynamic]int, context.temp_allocator)
	for rec, i in w.recs {
		item := wpd_str(w, fld_get(w, rec, f_item))
		if strings.has_prefix(item, "key_") || item == "phoenix" || wpd_str(w, fld_get(w, rec, f_next)) != "" || led[rec.name] {continue}
		if item == "" && fld_get(w, rec, f_count) == 0 {continue}
		append(&idx, i)
	}
	Content :: struct {item, count: u32}
	vals := make([]Content, len(idx), context.temp_allocator)
	for i, k in idx {vals[k] = {fld_get(w, w.recs[i], f_item), fld_get(w, w.recs[i], f_count)}}
	rng := rng_for(s.rando_seed, "treasures")
	rng_shuffle(&rng, vals)
	if rando_mode_of(s, RF_TREASURE) == 1 { 	// & Amounts: gil by up to ±50% (whole tens), items 1..about twice
		ra := rng_for(s.rando_seed, "treasure amounts")
		for &v in vals {
			c := i32(v.count)
			if c <= 0 {continue}
			if wpd_str(w, v.item) == "" {
				v.count = u32(max(10, i32(math.round(f64(c) * rng_factor(&ra, 0.5) / 10)) * 10))
			} else if strings.has_prefix(wpd_str(w, v.item), "it_") || strings.has_prefix(wpd_str(w, v.item), "material_") {
				v.count = u32(max(1, i32(math.round(f64(c) * (0.5 + rng_unit(&ra) * 1.5)))))
			}
		}
	}
	fmt.sbprintf(spoil, "\n== Treasures (box: item x count; no item: gil)\n")
	for i, k in idx {
		fld_set(w, w.recs[i], f_item, vals[k].item)
		fld_set(w, w.recs[i], f_count, vals[k].count)
		it := wpd_str(w, vals[k].item)
		fmt.sbprintf(spoil, "%s: %s x %d\n", w.recs[i].name, it == "" ? "gil" : it, vals[k].count)
	}
	fmt.sbprintf(log, "Randomizer: %d treasures shuffled\n", len(idx))
}

rando_shops :: proc(w: ^Wpd, s: Settings, log, spoil: ^strings.Builder) {
	fields := make([dynamic]string, context.temp_allocator)
	append(&fields, "sFlagItemId", "sUnlockEventID", "sShopNameLabel", "sSignId", "sExplanationLabel", "sUnkStringVal1")
	for k in 1 ..= SHOP_ITEMS {append(&fields, fmt.tprintf("sItemLabel%d", k))}
	f_flag := wpd_field(w, fields[:], "sFlagItemId")
	f_items: [SHOP_ITEMS]Fld
	for k in 0 ..< SHOP_ITEMS {f_items[k] = wpd_field(w, fields[:], fmt.tprintf("sItemLabel%d", k + 1))}
	if !f_flag.ok || !f_items[SHOP_ITEMS - 1].ok {fmt.sbprintf(log, "Randomizer: shop: fields not found, left as it is\n"); return}
	n_items, n_flags := 0, 0
	// one mapping of string offsets onto themselves (a permutation of the values seen), applied to every record
	permute :: proc(w: ^Wpd, fs: []Fld, rng: ^Rng) -> int {
		vals := make([dynamic]u32, context.temp_allocator)
		seen := make(map[u32]bool, allocator = context.temp_allocator)
		for rec in w.recs {
			for f in fs {
				v := fld_get(w, rec, f)
				if wpd_str(w, v) == "" || seen[v] {continue}
				seen[v] = true
				append(&vals, v)
			}
		}
		to := make([]u32, len(vals), context.temp_allocator)
		copy(to, vals[:])
		rng_shuffle(rng, to)
		m := make(map[u32]u32, allocator = context.temp_allocator)
		for v, k in vals {m[v] = to[k]}
		for rec in w.recs {for f in fs {if v, has := m[fld_get(w, rec, f)]; has {fld_set(w, rec, f, v)}}}
		return len(vals)
	}
	if rando_on_f(s, RF_SHOP_ITEMS) {rng := rng_for(s.rando_seed, "shop items"); n_items = permute(w, f_items[:], &rng)}
	if rando_on_f(s, RF_SHOP_PASSES) {rng := rng_for(s.rando_seed, "shop passes"); n_flags = permute(w, {f_flag}, &rng)}
	fmt.sbprintf(spoil, "\n== Shops (shop version: pass: items)\n")
	for rec in w.recs {
		fmt.sbprintf(spoil, "%s: %s:", rec.name, wpd_str(w, fld_get(w, rec, f_flag)))
		for f in f_items {if it := wpd_str(w, fld_get(w, rec, f)); it != "" {fmt.sbprintf(spoil, " %s", it)}}
		fmt.sbprintf(spoil, "\n")
	}
	fmt.sbprintf(log, "Randomizer: shops: %d items mapped, %d passes traded\n", n_items, n_flags)
}

rando_items :: proc(w: ^Wpd, s: Settings, log, spoil: ^strings.Builder) {
	f_buy := wpd_field(w, ITEM_FIELDS, "uPurchasePrice")
	f_sell := wpd_field(w, ITEM_FIELDS, "uSellPrice")
	f_genre := wpd_field(w, ITEM_FIELDS, "u6Genre")
	if !f_buy.ok || !f_sell.ok || !f_genre.ok {fmt.sbprintf(log, "Randomizer: item: fields not found, left as it is\n"); return}
	n, ng := 0, 0
	if v := rando_range(s, RF_PRICES); v > 0 {
		for rec in w.recs {
			buy, sell := fld_get(w, rec, f_buy), fld_get(w, rec, f_sell)
			if buy == 0 && sell == 0 {continue}
			rng := rng_for(s.rando_seed, fmt.tprintf("price %s", rec.name))
			f := rng_factor(&rng, v)
			fld_set(w, rec, f_buy, scale_u(buy, f))
			fld_set(w, rec, f_sell, scale_u(sell, f))
			n += 1
		}
	}
	if rando_on_f(s, RF_SYNTH) { 	// the accessories' synthesis groups
		idx := make([dynamic]int, context.temp_allocator)
		for rec, i in w.recs {if strings.has_prefix(rec.name, "acc_") {append(&idx, i)}}
		vals := make([]u32, len(idx), context.temp_allocator)
		for i, k in idx {vals[k] = fld_get(w, w.recs[i], f_genre)}
		rng := rng_for(s.rando_seed, "synthesis groups")
		rng_shuffle(&rng, vals)
		fmt.sbprintf(spoil, "\n== Synthesis groups (accessory: group)\n")
		for i, k in idx {fld_set(w, w.recs[i], f_genre, vals[k]); fmt.sbprintf(spoil, "%s: %d\n", w.recs[i].name, vals[k])}
		ng = len(idx)
	}
	fmt.sbprintf(log, "Randomizer: %d prices changed, %d synthesis groups traded\n", n, ng)
}

rando_equipment :: proc(w: ^Wpd, s: Settings, log, spoil: ^strings.Builder) {
	F :: proc(w: ^Wpd, n: string) -> Fld {return wpd_field(w, WEAPON_FIELDS, n)}
	f_str, f_mag, f_str_lv, f_mag_lv := F(w, "u16UnkVal6"), F(w, "u16UnkVal7"), F(w, "i16AttackModVal"), F(w, "i16MagicModVal")
	f_acc, f_acc_lv := F(w, "u16UnkVal5"), F(w, "i16StatusModVal")
	f_ab, f_ab2, f_ab3, f_help := F(w, "sAbility"), F(w, "sAbility2"), F(w, "sAbility3"), F(w, "sAbilityHelpStringId")
	f_kind0, f_kind1, f_mtype := F(w, "u8StatusModKind0"), F(w, "u8StatusModKind1"), F(w, "u4StatusModType")
	f_exp1, f_exp2 := F(w, "i10ExpRate1"), F(w, "i10ExpRate2")
	all := []Fld{f_str, f_mag, f_str_lv, f_mag_lv, f_acc, f_acc_lv, f_ab, f_ab2, f_ab3, f_help, f_kind0, f_kind1, f_mtype, f_exp1, f_exp2}
	for f in all {if !f.ok {fmt.sbprintf(log, "Randomizer: item_weapon: fields not found, left as it is\n"); return}}
	seed := s.rando_seed
	vary :: proc(w: ^Wpd, rec: Wpd_Rec, f: Fld, rng: ^Rng, v: f64, signed: bool, lo: i32 = 1) {
		fac := rng_factor(rng, v)
		if signed {
			x := fld_get_signed(w, rec, f)
			if x == 0 {return}
			y := i32(math.round(f64(x) * fac))
			top := i32(1) << uint(f.width - 1) - 1
			if x > 0 {y = clamp(y, lo, top)} else {y = clamp(y, -top, -1)}
			fld_set(w, rec, f, u32(y))
		} else {
			fld_set(w, rec, f, min(scale_u(fld_get(w, rec, f), fac), fld_max(f)))
		}
	}
	n, ne := 0, 0
	if v := rando_range(s, RF_EQUIP); v > 0 {
		for rec in w.recs {
			rng := rng_for(seed, fmt.tprintf("equip %s", rec.name))
			switch {
			case strings.has_prefix(rec.name, "wea_"):
				vary(w, rec, f_str, &rng, v, false); vary(w, rec, f_mag, &rng, v, false)
				vary(w, rec, f_str_lv, &rng, v, true); vary(w, rec, f_mag_lv, &rng, v, true)
				n += 1
			case strings.has_prefix(rec.name, "acc_"):
				vary(w, rec, f_acc, &rng, v, false); vary(w, rec, f_acc_lv, &rng, v, true)
				n += 1
			}
		}
	}
	if v := rando_range(s, RF_EXP); v > 0 {
		for rec in w.recs {
			if !strings.has_prefix(rec.name, "wea_") && !strings.has_prefix(rec.name, "acc_") {continue}
			rng := rng_for(seed, fmt.tprintf("exp %s", rec.name))
			vary(w, rec, f_exp1, &rng, v, true); vary(w, rec, f_exp2, &rng, v, true)
			ne += 1
		}
	}
	np := 0
	if rando_on_f(s, RF_WPASSIVE) { 	// within each character's weapons (wea_<who>_*)
		groups := make(map[string][dynamic]int, allocator = context.temp_allocator)
		for rec, i in w.recs {
			if !strings.has_prefix(rec.name, "wea_") || len(rec.name) < 8 || wpd_str(w, fld_get(w, rec, f_ab)) == "" {continue}
			who := rec.name[:8]
			if who not_in groups {groups[who] = make([dynamic]int, context.temp_allocator)}
			append(&groups[who], i)
		}
		keys := make([dynamic]string, context.temp_allocator)
		for k in groups {append(&keys, k)}
		slice.sort(keys[:])
		fmt.sbprintf(spoil, "\n== Weapon passives (weapon: ability)\n")
		Passive :: struct {ab, help: u32}
		for k in keys {
			idx := groups[k]
			vals := make([]Passive, len(idx), context.temp_allocator)
			for i, j in idx {vals[j] = {fld_get(w, w.recs[i], f_ab), fld_get(w, w.recs[i], f_help)}}
			rng := rng_for(seed, fmt.tprintf("weapon passives %s", k))
			rng_shuffle(&rng, vals)
			for i, j in idx {
				fld_set(w, w.recs[i], f_ab, vals[j].ab)
				fld_set(w, w.recs[i], f_help, vals[j].help)
				fmt.sbprintf(spoil, "%s: %s\n", w.recs[i].name, wpd_str(w, vals[j].ab))
			}
			np += len(idx)
		}
	}
	na := 0
	if rando_on_f(s, RF_ACC) { 	// accessory families (acc_NNN_*) of as many tiers trade their effects, tier for tier
		effect := []Fld{f_ab, f_ab2, f_ab3, f_help, f_kind0, f_kind1, f_mtype, f_acc, f_acc_lv}
		fams := make(map[string][dynamic]int, allocator = context.temp_allocator)
		for rec, i in w.recs {
			if !strings.has_prefix(rec.name, "acc_") || len(rec.name) < 7 {continue}
			fam := rec.name[:7]
			if fam not_in fams {fams[fam] = make([dynamic]int, context.temp_allocator)}
			append(&fams[fam], i)
		}
		names := make([dynamic]string, context.temp_allocator)
		for k in fams {append(&names, k)}
		slice.sort(names[:])
		// the effects as they were (all read before any is written)
		orig := make([][9]u32, len(w.recs), context.temp_allocator)
		for rec, i in w.recs {for f, j in effect {orig[i][j] = fld_get(w, rec, f)}}
		by_tiers := make(map[int][dynamic]string, allocator = context.temp_allocator)
		for k in names {
			t := len(fams[k])
			if t not_in by_tiers {by_tiers[t] = make([dynamic]string, context.temp_allocator)}
			append(&by_tiers[t], k)
		}
		tiers := make([dynamic]int, context.temp_allocator)
		for t in by_tiers {append(&tiers, t)}
		slice.sort(tiers[:])
		fmt.sbprintf(spoil, "\n== Accessory effects (family: now does what this family did)\n")
		for t in tiers {
			group := by_tiers[t]
			to := make([]string, len(group), context.temp_allocator)
			copy(to, group[:])
			rng := rng_for(seed, fmt.tprintf("accessories %d", t))
			rng_shuffle(&rng, to)
			for fam, k in group {
				if to[k] == fam {continue}
				for i, tier in fams[fam] {
					src := fams[to[k]][tier]
					for f, j in effect {fld_set(w, w.recs[i], f, orig[src][j])}
				}
				fmt.sbprintf(spoil, "%s: %s\n", fam, to[k])
				na += len(fams[fam])
			}
		}
	}
	fmt.sbprintf(log, "Randomizer: equipment: %d stats, %d EXP rates changed, %d passives, %d accessory effects traded\n", n, ne, np, na)
}

// ---- filelist remaps (Encounters, Music): path -> the path whose data it gets instead, for one region's archive.
// fl: its filelist; af: the archive (tables read from it). Paths not in the map stay.
MUSIC_KEEP :: []string{"music_fanfare", "music_result", "music_6gameover"}
rando_remaps :: proc(s: Settings, fl: ^Filelist, af: ^os.File, log, spoil: ^strings.Builder) -> map[string]string {
	out := make(map[string]string, allocator = context.temp_allocator)
	by_path := make(map[string][]string, allocator = context.temp_allocator)
	for e in fl.entries {
		parts := strings.split_n(e.text, ":", 4, context.temp_allocator)
		if len(parts) == 4 {by_path[parts[3]] = parts}
	}
	if rando_on_f(s, RF_MUSIC) {
		music := make([dynamic]string, context.temp_allocator)
		for p in by_path {
			b := filepath.stem(filepath.stem(filepath.base(p))) // (music_x.win32.scd -> music_x)
			if !strings.has_prefix(p, "sound/pack/8000/") || !strings.has_prefix(b, "music_") || !strings.has_suffix(p, ".scd") {continue}
			if slice.contains(MUSIC_KEEP, b) {continue}
			append(&music, p)
		}
		// (by name, the region's folder left out: both regions get the same order)
		slice.sort_by(music[:], proc(a, b: string) -> bool {return filepath.base(a) < filepath.base(b)})
		to := make([]string, len(music), context.temp_allocator)
		copy(to, music[:])
		rng := rng_for(s.rando_seed, "music")
		rng_shuffle(&rng, to)
		fmt.sbprintf(spoil, "\n== Music (track: plays instead)\n")
		for p, k in music {
			if to[k] != p {out[p] = to[k]}
			fmt.sbprintf(spoil, "%s: %s\n", filepath.base(p), filepath.base(to[k]))
		}
		fmt.sbprintf(log, "Randomizer: %d music tracks traded\n", len(music))
	}
	if rando_on_f(s, RF_ENCOUNTERS) {rando_encounters(s, by_path, af, &out, log, spoil)}
	return out
}

@(private = "file")
rando_encounters :: proc(s: Settings, by_path: map[string][]string, af: ^os.File, out: ^map[string]string, log, spoil: ^strings.Builder) {
	table :: proc(by_path: map[string][]string, af: ^os.File, path: string) -> (w: Wpd, ok: bool) {
		parts, has := by_path[path]
		if !has {return}
		d, dok := archive_entry(af, parts)
		if !dok {return}
		return wpd_open(d)
	}
	scene, sok := table(by_path, af, "db/resident/bt_scene.wdb")
	missions, mok := table(by_path, af, "db/resident/mission.wdb")
	if !sok || !mok {fmt.sbprintf(log, "Randomizer: encounters: the battle tables cannot be read, left as they are\n"); return}
	// the missions' battles
	f_bs := wpd_field(&missions, MISSION_FIELDS, "iBattleSceneNum")
	if !f_bs.ok {fmt.sbprintf(log, "Randomizer: encounters: mission fields not found, left as they are\n"); return}
	mission := make(map[string]bool, allocator = context.temp_allocator)
	for rec in missions.recs {if n := fld_get(&missions, rec, f_bs); n != 0 {mission[fmt.tprintf("btsc%05d", n)] = true}}
	// each battle's enemies (its entry's m... strings)
	Battle :: struct {
		name, arena: string,
		enemies:     []string,
	}
	battles := make([dynamic]Battle, context.temp_allocator)
	met := make(map[string]int, allocator = context.temp_allocator)
	for rec in scene.recs {
		if !strings.has_prefix(rec.name, "btsc") || len(rec.name) != 9 {continue}
		path := fmt.tprintf("btscene/wdb/entry/%s.wdb", rec.name)
		ew, eok := table(by_path, af, path)
		if !eok {continue}
		ens := make([dynamic]string, context.temp_allocator)
		for x in strings.split(string(ew.str), "\x00", context.temp_allocator) {
			if len(x) >= 2 && x[0] == 'm' && x[1] >= '0' && x[1] <= '9' && !slice.contains(ens[:], x) {append(&ens, x)}
		}
		slice.sort(ens[:])
		for x in ens {met[x] += 1}
		str :: proc(w: ^Wpd, r: Wpd_Rec, k: int) -> string {return wpd_str(w, wpd_word(w, r, k))}
		scripted := false
		for k in ([5]int{6, 7, 8, 11, 12}) {if str(&scene, rec, k) != "" {scripted = true}}
		arena := str(&scene, rec, BS_ARENA)
		ch, _ := strconv.parse_int(rec.name[4:6])
		if scripted || len(ens) == 0 || arena == "" || arena == "mset_test_btl" || ch < 3 || ch >= 20 || mission[rec.name] {continue}
		append(&battles, Battle{rec.name, fmt.tprintf("%s|%s", arena, str(&scene, rec, BS_ARENA + 1)), ens[:]})
	}
	subset :: proc(a, b: []string) -> bool {for x in a {if !slice.contains(b, x) {return false}}; return true}
	fmt.sbprintf(spoil, "\n== Encounters (battle: now has the formation of)\n")
	n := 0
	for b in battles {
		once := true
		for x in b.enemies {if met[x] < 2 {once = false}} // (an enemy of this battle only: a boss)
		if !once {continue}
		cand := make([dynamic]string, context.temp_allocator)
		for c in battles {if c.arena == b.arena && subset(c.enemies, b.enemies) {append(&cand, c.name)}}
		if len(cand) < 2 {continue}
		rng := rng_for(s.rando_seed, fmt.tprintf("encounter %s", b.name))
		pick := cand[rng_below(&rng, len(cand))]
		if pick == b.name {continue}
		out[fmt.tprintf("btscene/wdb/entry/%s.wdb", b.name)] = fmt.tprintf("btscene/wdb/entry/%s.wdb", pick)
		fmt.sbprintf(spoil, "%s: %s\n", b.name, pick)
		n += 1
	}
	fmt.sbprintf(log, "Randomizer: %d of %d battles given another formation\n", n, len(battles))
}

// (mods_make's run: the spoiler log so far, and what is already in it -- each region has the same tables)
rando_spoil: strings.Builder
rando_spoiled: map[string]bool

// the spoiler log beside the tables (<data>/mods/randomizer_spoiler.txt): the seed, the features and what moved where
rando_spoiler_write :: proc(dir: string, spoil: string) {
	p := pjoin({dir, "randomizer_spoiler.txt"}, context.temp_allocator)
	if strings.trim_space(spoil) == "" && !rando_any(settings) {_ = os.remove(p); return}
	b := strings.builder_make(context.temp_allocator)
	fmt.sbprintf(&b, "WhiteRecomp randomizer %d: seed %08X\n", RANDO_VERSION, settings.rando_seed)
	for f, k in RANDO_FEATS {
		if !settings.rando_feat[k] {continue}
		fmt.sbprintf(&b, "%s %s\n", f.name, len(f.modes) > 0 ? f.modes[rando_mode_of(settings, k)] : "On")
	}
	strings.write_string(&b, spoil)
	_ = make_dirs(dir)
	_ = os.write_entire_file(p, transmute([]u8)strings.to_string(b))
}
