/* xrc_gestalt.c - FINAL FANTASY XIII: the press that ends an Eidolon battle (X / Square, "Gestalt Mode") not lost.
 *
 * The retail game has a bug players know since 2014 (mostly met at Odin): the gauge is full, the prompt is up, X does nothing, and
 * the party leader's Doom runs out; a restart of the game clears it. The way of that press in the game: the window with the input
 * focus turns the button into command 0x17 (00c143d0 -> 00c13c90), that calls 004bf200, which posts the battle message 0x4d, and
 * 005057a0 takes it -- the gauge full (battle +0x3c8 == +0x3cc), no other sequence under way -- by setting the battle's flag 0xa.
 * Everything up to 004bf200 is the menus' state, not the battle's. So: when X goes down in an Eidolon battle (flag 0xe) with the
 * gauge full, and a quarter of a second later the battle has not taken it, 004bf200 is called here, as the window would have.
 * The battle's own checks stay: a press it refuses is refused. Each such press is logged with the flags 005057a0 looks at.
 * XRC_GESTALT_FIX=0: off. */
#include "xrc_rt.h"
#include "xrc_env.h"
#include "xrc_quiet.h"
#ifndef XRC_GAME_FF13
#define XRC_GAME_FF13 1
#endif
#if XRC_GAME_FF13 && !defined(XRC_GAME_XIII2) && !defined(XRC_GAME_LR)
#define BATTLE M32(0x027fd208u)
#define WAIT_US 250000ull
volatile unsigned xrc_gest_x; /* (hle_dinput.c: X down in what the game last read -- 1 the keyboard, 2 the controller) */
static int flag(u32 b, u32 n) { return (int)(M32(b + 0x38u + 4u * (n / 32u)) >> (n & 31u) & 1u); }
static int full(u32 b) { return flag(b, 0xe) && (s32)M32(b + 0x3ccu) > 0 && M32(b + 0x3c8u) == M32(b + 0x3ccu); }
static u32 call0(XCtx *c, u32 fn) {
	u32 a = c->eax, cx = c->ecx, d = c->edx, r = xrc_call_guest(c, fn, 0, 0);
	c->eax = a; c->ecx = cx; c->edx = d;
	return r;
}
void xrc_gestalt_frame(XCtx *c) { /* (hle_d3d9.c, at present, on the game's main thread) */
	static int on = -1, step, who;
	static unsigned was, env;
	static unsigned long long t0;
	unsigned x = xrc_gest_x, down = x & ~was;
	u32 b = BATTLE;
	was = x;
	if (on < 0 || XRC_ENV_CHANGED(env)) { const char *e = xrc_getenv("XRC_GESTALT_FIX"); on = !(e && *e == '0'); }
	if (!on || b < 0x10000u || b > 0xfff00000u) { step = 0; return; }
#ifndef XRC_NO_TOOLS
	{ /* XRC_GESTALT_TEST=1: any battle made an Eidolon battle with a full gauge at the first press of X; =2: and the game's own way shut
	   * (the menus' lock, [028337b4] + 0x1910 bit 1), as the bug does */
		static int test = -1;
		if (test < 0) test = xrc_tool_env("XRC_GESTALT_TEST") ? atoi(xrc_tool_env("XRC_GESTALT_TEST")) : 0;
		if (test && M32(b + 0x44u) == 6u && (down || step)) {
			u32 g = M32(0x028337b4u);
			if (!flag(b, 0xa)) { M32(b + 0x38u) |= 1u << 0xe; M32(b + 0x3ccu) = M32(b + 0x3c8u) = 1000u; }
			if (test == 2 && g > 0x10000u) { if (step < 2) M32(g + 0x1910u) |= 2u; else M32(g + 0x1910u) &= ~2u; }
		}
	}
#endif
	if (step == 0) {
		if (!down || M32(b + 0x44u) != 6u || !full(b) || flag(b, 0xa)) return;
		step = 1; who = (int)down; t0 = xrc_now_us();
		return;
	}
	if (flag(b, 0xa) || M32(b + 0x44u) != 6u || !full(b)) { /* (taken) */
		if (step == 2) xrc_log("xrc: gestalt: the press given to the battle was taken\n");
#ifndef XRC_NO_TOOLS
		else xrc_log("xrc: gestalt: the game took the press itself\n");
#endif
		step = 0;
		return;
	}
	if (xrc_now_us() - t0 < WAIT_US) return;
	if (step == 1) {
		u32 ready = call0(c, 0x004bb910u);
		xrc_log("xrc: gestalt: X (%s) pressed with the gauge full and not taken: battle %s, flags%s%s%s%s%s%s%s%s, a request %s\n", who & 2 ? "controller" : "keyboard", ready ? "ready" : "not ready",
		        flag(b, 9) ? " 9" : "", flag(b, 0x26) ? " 26" : "", flag(b, 0x34) ? " 34" : "", flag(b, 0x3b) ? " 3b" : "", flag(b, 0x45) ? " 45" : "", flag(b, 0x4b) ? " 4b" : "",
		        flag(b, 0x4f) ? " 4f" : "", flag(b, 0x11) ? " (prompt up)" : " (no prompt)", M32(b + 0x21cu) ? "waiting" : "free");
		if (!ready) { step = 0; return; }
		call0(c, 0x004bf200u);
		step = 2; t0 = xrc_now_us();
		return;
	}
	xrc_log("xrc: gestalt: the battle refused it\n");
	step = 0;
}
#endif
