#include "gh5Slider.h"
#include "core\Patcher.h"
#include "gh3\GH3GlobalAddresses.h"
#include "gh3\GlobalMap.h"
#include "gh3\QbKey.h"
#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>

// Fret highway lights / button_checker use GetHeldPattern's hold_pattern.
// Note hit logic uses ADDR_pressedFrets. Hook both so the bar lights frets
// AND registers as held for gameplay.
// Also synthesize XInput face buttons from LX so Aspyr's input path sees
// real fret presses (same path as neck buttons) — required for lights.
static void * const getHeldPatternDetour = (void *)0x0041A586;
static const uint32_t getHeldPatternReturn = 0x0041A58E;

static void * const pressedFretsReadyDetour = (void *)0x00431B43;
static const uint32_t pressedFretsReadyReturn = 0x00431B48;

static GH3P::Patcher g_patcher = GH3P::Patcher(__FILE__);

enum FretMask : uint32_t
{
	ORANGE = 0x00001,
	BLUE   = 0x00010,
	YELLOW = 0x00100,
	RED    = 0x01000,
	GREEN  = 0x10000,
	OPEN   = 0x22222, // tapHopoChord open-note sentinel
};

// Xbox 360 / Santroller guitar XInput buttons (matches live neck mapping).
enum XInputFret : uint16_t
{
	XI_GREEN  = 0x1000, // A
	XI_RED    = 0x2000, // B
	XI_BLUE   = 0x4000, // X
	XI_YELLOW = 0x8000, // Y
	XI_ORANGE = 0x0100, // LB
};

struct WTZone
{
	int8_t value;
	uint32_t mask;
};

// Native GHWT guitar_touch_patterns (scripts/guitar/guitar_input_touch.q),
// decompiled from WT DE qb.pak. touch_value is the strip axis (int8).
// Neighbor pairs are first-class zones — sliding between frets reports the
// pair, matching World Tour exactly. No custom priority/tie-break rules.
// Our Santroller firmware emits these exact values on LX high byte ^ 0x80;
// untouched reports 0 (zone byte 0x80).
static const WTZone g_zones[] = {
	{ -107, GREEN },            // 0x10000
	{ -80,  GREEN | RED },      // 0x11000
	{ -51,  RED },              // 0x1000
	{ -26,  RED | YELLOW },     // 0x1100
	{ 26,   YELLOW },           // 0x100
	{ 46,   YELLOW | BLUE },    // 0x110
	{ 72,   BLUE },             // 0x10
	{ 99,   BLUE | ORANGE },    // 0x11
	{ 127,  ORANGE },           // 0x1
};
static const int g_zoneCount = sizeof(g_zones) / sizeof(g_zones[0]);
static const uint32_t kFretBits = GREEN | RED | YELLOW | BLUE | ORANGE | OPEN;
static const uint16_t kXiFretBits = XI_GREEN | XI_RED | XI_YELLOW | XI_BLUE | XI_ORANGE;

typedef DWORD (WINAPI *XInputGetState_t)(DWORD, void *);

#pragma pack(push, 1)
struct XINPUT_GAMEPAD_LOCAL
{
	WORD wButtons;
	BYTE bLeftTrigger;
	BYTE bRightTrigger;
	SHORT sThumbLX;
	SHORT sThumbLY;
	SHORT sThumbRX;
	SHORT sThumbRY;
};
struct XINPUT_STATE_LOCAL
{
	DWORD dwPacketNumber;
	XINPUT_GAMEPAD_LOCAL Gamepad;
};
#pragma pack(pop)

static XInputGetState_t g_xinputGetState = nullptr; // trampoline → real
static void *g_xinputGetStateAddr = nullptr;
static uint8_t g_xinputOrigBytes[16] = {};
static uint8_t g_xinputTrampoline[32] = {};
static bool g_xinputHooked = false;

static int g_userIndex = 0;
static bool g_resolvedSlot = false;
static uint32_t g_lastMaskBySlot[4] = {};
static int g_lastPublishStatus[2] = { -1, -1 };
static HANDLE g_log = INVALID_HANDLE_VALUE;

// Declared by gh5_touch_glow.q before this bridge is used.  We deliberately
// update existing integer nodes only; inserting a node into Aspyr's global
// hash map from the input hook was the source of the old crash.
static const GH3::QbKey g_touchMaskKeys[2] = {
	GH3::QbKey("gh5_touch_glow_mask_p1"),
	GH3::QbKey("gh5_touch_glow_mask_p2"),
};

// GAME.EXE stores a pointer to the global-map bucket array at 0xC03AA8.
// GH3::GlobalMap::Nodes() treats that address as the array itself, so its
// GetItem() cannot find dynamically loaded mod globals. Keep this correction
// local to the slider plugin rather than changing every existing plugin.
static GH3::HashMapNode *FindGlobalMapItem(GH3::QbKey key)
{
	GH3::HashMapNode ***mapPointer = reinterpret_cast<GH3::HashMapNode ***>(0x00C03AA8);
	GH3::HashMapNode **buckets = mapPointer != nullptr ? *mapPointer : nullptr;
	if (buckets == nullptr)
		return nullptr;

	GH3::HashMapNode *node = buckets[static_cast<uint32_t>(key) & GH3::GlobalMap::IndexMask()];
	while (node != nullptr)
	{
		if (node->key == key)
			return node;
		node = node->nextItem;
	}
	return nullptr;
}

static void LogLine(const char *msg)
{
	if (g_log == INVALID_HANDLE_VALUE)
	{
		g_log = CreateFileA("plugins\\_gh5slider.txt", GENERIC_WRITE, FILE_SHARE_READ,
			nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (g_log == INVALID_HANDLE_VALUE)
			return;
	}
	DWORD written = 0;
	WriteFile(g_log, msg, (DWORD)strlen(msg), &written, nullptr);
	WriteFile(g_log, "\r\n", 2, &written, nullptr);
	FlushFileBuffers(g_log);
}

static uint32_t MaskFromTouchValue(int8_t value)
{
	// Untouched strip reads 0 on this firmware (Santroller zone byte 0x80).
	// WT quantizes to the nearest touch_value with no switch frames
	// (touch_pattern_switch_frames = 0 in guitar_tweaks.q).
	if (value >= -2 && value <= 2)
		return 0;
	int bestDist = 256;
	uint32_t bestMask = 0;
	for (int i = 0; i < g_zoneCount; ++i)
	{
		int d = abs((int)value - (int)g_zones[i].value);
		if (d < bestDist)
		{
			bestDist = d;
			bestMask = g_zones[i].mask;
		}
	}
	return bestMask;
}

static uint32_t SliderMaskFromLX(SHORT lx)
{
	// Santroller: WT touch_value lives in the LX high byte
	// (zone byte = (lx >> 8) ^ 0x80, so value = signed high byte).
	return MaskFromTouchValue((int8_t)(lx >> 8));
}

static void PublishSliderStateForSlot(DWORD userIndex, uint32_t mask)
{
	if (userIndex > 1)
		return;

	GH3::HashMapNode *node = FindGlobalMapItem(g_touchMaskKeys[userIndex]);
	int status = node == nullptr ? 0 : (node->itemType == GH3::TypeInt ? 1 : 2);
	if (status != g_lastPublishStatus[userIndex])
	{
		g_lastPublishStatus[userIndex] = status;
		char buf[128];
		if (node == nullptr)
			wsprintfA(buf, "glow bridge slot=%u: global mask not found", (unsigned)userIndex);
		else
			wsprintfA(buf, "glow bridge slot=%u: global mask type=%u %s", (unsigned)userIndex,
				(unsigned)node->itemType, status == 1 ? "ready" : "wrong type");
		LogLine(buf);
	}
	if (status == 1)
		node->value = mask;
}

static uint16_t XButtonsFromFretMask(uint32_t mask)
{
	uint16_t b = 0;
	if (mask & GREEN)  b |= XI_GREEN;
	if (mask & RED)    b |= XI_RED;
	if (mask & YELLOW) b |= XI_YELLOW;
	if (mask & BLUE)   b |= XI_BLUE;
	if (mask & ORANGE) b |= XI_ORANGE;
	return b;
}

static void ApplySliderToState(XINPUT_STATE_LOCAL *state, DWORD userIndex)
{
	uint32_t mask = SliderMaskFromLX(state->Gamepad.sThumbLX);
	PublishSliderStateForSlot(userIndex, mask);
	if (mask)
	{
		// Strip zone owns the frets: clear neck fret buttons, set zone frets.
		WORD btns = (WORD)(state->Gamepad.wButtons & ~kXiFretBits);
		btns = (WORD)(btns | XButtonsFromFretMask(mask));
		state->Gamepad.wButtons = btns;
	}

	if (userIndex < 4 && mask != g_lastMaskBySlot[userIndex])
	{
		g_lastMaskBySlot[userIndex] = mask;
		char buf[96];
		wsprintfA(buf, "xi slot=%u LX=%d mask=0x%X btns=0x%X",
			(unsigned)userIndex, (int)state->Gamepad.sThumbLX, mask,
			(unsigned)state->Gamepad.wButtons);
		LogLine(buf);
	}
}

static DWORD WINAPI HookedXInputGetState(DWORD userIndex, void *pState)
{
	DWORD result = g_xinputGetState(userIndex, pState);
	if (result == 0 && pState)
		ApplySliderToState((XINPUT_STATE_LOCAL *)pState, userIndex);
	else
	{
		PublishSliderStateForSlot(userIndex, 0);
		if (userIndex < 4)
			g_lastMaskBySlot[userIndex] = 0;
	}
	return result;
}

static bool InstallXInputHook(HMODULE mod)
{
	FARPROC proc = GetProcAddress(mod, "XInputGetState");
	if (!proc)
		return false;

	g_xinputGetStateAddr = (void *)proc;

	// 5-byte near jmp. Both WOW64 xinput1_3/1_4 start with a clean
	// 5-byte boundary (push ebp / mov edi,edi + push ebp).
	const size_t steal = 5;
	memcpy(g_xinputOrigBytes, proc, steal);

	DWORD oldProt = 0;
	VirtualProtect(g_xinputTrampoline, sizeof(g_xinputTrampoline), PAGE_EXECUTE_READWRITE, &oldProt);
	memcpy(g_xinputTrampoline, g_xinputOrigBytes, steal);
	g_xinputTrampoline[steal] = 0xE9;
	int32_t back = (int32_t)((uint8_t *)proc + steal - (g_xinputTrampoline + steal + 5));
	memcpy(g_xinputTrampoline + steal + 1, &back, 4);
	FlushInstructionCache(GetCurrentProcess(), g_xinputTrampoline, sizeof(g_xinputTrampoline));

	g_xinputGetState = (XInputGetState_t)(void *)g_xinputTrampoline;

	uint8_t patch[5];
	patch[0] = 0xE9;
	int32_t rel = (int32_t)((uint8_t *)&HookedXInputGetState - ((uint8_t *)proc + 5));
	memcpy(patch + 1, &rel, 4);

	DWORD old = 0;
	if (!VirtualProtect(proc, steal, PAGE_EXECUTE_READWRITE, &old))
		return false;
	memcpy(proc, patch, 5);
	VirtualProtect(proc, steal, old, &old);
	FlushInstructionCache(GetCurrentProcess(), proc, steal);

	g_xinputHooked = true;
	return true;
}

static void ResolveXInput()
{
	if (g_xinputGetState)
		return;

	const wchar_t *dlls[] = {
		L"xinput1_3.dll", // Aspyr GH3 prefers 1_3
		L"xinput1_4.dll",
		L"xinput9_1_0.dll",
	};
	for (int i = 0; i < 3; ++i)
	{
		HMODULE mod = LoadLibraryW(dlls[i]);
		if (!mod)
			continue;
		if (InstallXInputHook(mod))
		{
			char buf[64];
			wsprintfA(buf, "XInput hooked (%d)", i);
			LogLine(buf);
			return;
		}
		g_xinputGetState = (XInputGetState_t)GetProcAddress(mod, "XInputGetState");
		if (g_xinputGetState)
		{
			LogLine("XInput resolved (no hook)");
			return;
		}
	}
	LogLine("XInput NOT found");
}

static uint32_t ReadSliderFretMask()
{
	ResolveXInput();
	if (!g_xinputGetState)
		return 0;

	XINPUT_STATE_LOCAL state;
	memset(&state, 0, sizeof(state));

	auto trySlot = [&](DWORD i) -> uint32_t {
		if (g_xinputGetState(i, &state) != 0)
		{
			PublishSliderStateForSlot(i, 0);
			return 0xFFFFFFFFu; // empty
		}
		// trampoline returns raw state (no button synth) — LX only
		uint32_t mask = SliderMaskFromLX(state.Gamepad.sThumbLX);
		PublishSliderStateForSlot(i, mask);
		return mask;
	};

	uint32_t result = 0;

	if (g_resolvedSlot)
	{
		uint32_t m = trySlot((DWORD)g_userIndex);
		if (m != 0xFFFFFFFFu)
		{
			if (g_userIndex < 4 && m != g_lastMaskBySlot[g_userIndex] && !g_xinputHooked)
			{
				g_lastMaskBySlot[g_userIndex] = m;
				char buf[96];
				wsprintfA(buf, "slot %d LX=%d mask=0x%X", g_userIndex, (int)state.Gamepad.sThumbLX, m);
				LogLine(buf);
			}
			return m;
		}
		g_resolvedSlot = false;
	}

	int fallback = -1;
	SHORT fallbackLx = 0;
	for (DWORD i = 0; i < 4; ++i)
	{
		uint32_t m = trySlot(i);
		if (m == 0xFFFFFFFFu)
			continue;
		if (fallback < 0)
		{
			fallback = (int)i;
			fallbackLx = state.Gamepad.sThumbLX;
		}
		if (state.Gamepad.sThumbLX != 0)
		{
			g_userIndex = (int)i;
			g_resolvedSlot = true;
			if (g_userIndex < 4 && m != g_lastMaskBySlot[g_userIndex] && !g_xinputHooked)
			{
				g_lastMaskBySlot[g_userIndex] = m;
				char buf[96];
				wsprintfA(buf, "lock slot %d LX=%d mask=0x%X", g_userIndex, (int)state.Gamepad.sThumbLX, m);
				LogLine(buf);
			}
			return m;
		}
	}
	if (fallback >= 0)
	{
		g_userIndex = fallback;
		g_resolvedSlot = true;
		result = SliderMaskFromLX(fallbackLx);
		PublishSliderStateForSlot((DWORD)fallback, result);
	}
	return result;
}

// Pressed-fret injection is called with the engine player index.  Resolve that
// controller directly so P1 and P2 can publish and consume independent masks.
static uint32_t ReadSliderFretMaskForSlot(DWORD userIndex)
{
	ResolveXInput();
	if (!g_xinputGetState || userIndex > 3)
	{
		PublishSliderStateForSlot(userIndex, 0);
		return 0;
	}

	XINPUT_STATE_LOCAL state;
	memset(&state, 0, sizeof(state));
	if (g_xinputGetState(userIndex, &state) != 0)
	{
		PublishSliderStateForSlot(userIndex, 0);
		return 0;
	}

	uint32_t mask = SliderMaskFromLX(state.Gamepad.sThumbLX);
	PublishSliderStateForSlot(userIndex, mask);
	return mask;
}

// Replace frets with the current slider zone (singles and neighbor pairs).
static void ApplySliderMask(uint32_t *dest)
{
	uint32_t slider = ReadSliderFretMask();
	if (slider == 0)
		return; // open / no touch — leave neck frets alone
	*dest = (*dest & ~kFretBits) | slider;
}

// Called with pointer to the local hold_pattern about to be published.
static void __stdcall OrSliderIntoHoldPattern(uint32_t *holdPattern)
{
	ApplySliderMask(holdPattern);
}

__declspec(naked) void OrSliderIntoHoldPatternNaked()
{
	__asm
	{
		// Displaced from 0x41A586 (8 bytes):
		//   mov ecx, [esp+4]
		//   mov edx, [esp+18h]
		lea eax, [esp + 4];
		pushad;
		push eax;
		call OrSliderIntoHoldPattern;
		popad;

		mov ecx, [esp + 4];
		mov edx, [esp + 18h];
		jmp getHeldPatternReturn; // push ecx ...
	}
}

static void __stdcall InjectSliderFrets(uint32_t pIdx)
{
	if (pIdx > 1)
		return;

	uint32_t slider = ReadSliderFretMaskForSlot(pIdx);
	if (slider != 0)
		((uint32_t *)ADDR_pressedFrets)[pIdx] =
			(((uint32_t *)ADDR_pressedFrets)[pIdx] & ~kFretBits) | slider;
}

__declspec(naked) void InjectSliderFretsNaked()
{
	__asm
	{
		pushad;
		push ecx;
		call InjectSliderFrets;
		popad;

		mov edx, 1;
		jmp pressedFretsReadyReturn;
	}
}

void ApplyHack()
{
	LogLine("GH5Slider ApplyHack");
	ResolveXInput();

	// 8-byte steal at GetHeldPattern hold_pattern publish site
	g_patcher.WriteJmp(getHeldPatternDetour, &OrSliderIntoHoldPatternNaked);
	g_patcher.WriteNOPs((uint8_t *)getHeldPatternDetour + 5, 3);

	g_patcher.WriteJmp(pressedFretsReadyDetour, &InjectSliderFretsNaked);
}
