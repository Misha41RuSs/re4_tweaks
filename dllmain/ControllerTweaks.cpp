#include <iostream>
#include "dllmain.h"
#include "Settings.h"
#include "Patches.h"
#include "input.hpp"

// XInput constants — defined manually to avoid include-order issues with Xinput.h
#ifndef XINPUT_GAMEPAD_LEFT_THUMB
#define XINPUT_GAMEPAD_LEFT_THUMB 0x0040
#endif
#ifndef XINPUT_GAMEPAD_LEFT_SHOULDER
#define XINPUT_GAMEPAD_LEFT_SHOULDER 0x0100
#endif
#ifndef XINPUT_GAMEPAD_RIGHT_SHOULDER
#define XINPUT_GAMEPAD_RIGHT_SHOULDER 0x0200
#endif
#ifndef XINPUT_GAMEPAD_A
#define XINPUT_GAMEPAD_A  0x1000
#endif
#ifndef XINPUT_GAMEPAD_B
#define XINPUT_GAMEPAD_B  0x2000
#endif

// Minimal XINPUT_STATE layout (matches the real struct exactly for 32-bit)
struct MY_XINPUT_GAMEPAD {
	WORD  wButtons;
	BYTE  bLeftTrigger;
	BYTE  bRightTrigger;
	SHORT sThumbLX;
	SHORT sThumbLY;
	SHORT sThumbRX;
	SHORT sThumbRY;
};
struct MY_XINPUT_STATE {
	DWORD            dwPacketNumber;
	MY_XINPUT_GAMEPAD Gamepad;
};

uintptr_t* ptrAimSpeedFldAddr;

int* g_XInputDeadzone_LS;
int* g_XInputDeadzone_RS;

int iDefaultXIDeadzone_LS = 7849;
int iDefaultXIDeadzone_RS = 8689;

float* fAnalogLX;
float* fAnalogLY;
float* fAnalogRX;
float* fAnalogRY;

int RawAnalogLX;
int RawAnalogLY;

#include "../external/eHooking/Hook.h"

// -----------------------------------------------------------------------
// XInputGetState API hook — alias B button (and full-forward stick) to A.
// This fires BEFORE the game's PadXinputRead processes the raw XInput state,
// so the game's own JOY→KEY translation sees JOY_A and sets KEY_RUN.
// -----------------------------------------------------------------------
typedef DWORD(WINAPI* PFN_XInputGetState)(DWORD, MY_XINPUT_STATE*);
static PFN_XInputGetState g_realXInputGetState = nullptr;

static DWORD WINAPI MyXInputGetState(DWORD dwUserIndex, MY_XINPUT_STATE* pState)
{
	DWORD result = g_realXInputGetState(dwUserIndex, pState);
	if (result == ERROR_SUCCESS && pState)
	{
		WORD& btn = pState->Gamepad.wButtons;

		// We use a static variable to keep track of the sprint toggle state.
		// NOTE: XInputGetState is polled continuously, so static state per game works fine.
		static bool s_bSprintToggle = false;
		static bool s_prevL3 = false;

		bool bL3_down = (btn & XINPUT_GAMEPAD_LEFT_THUMB) != 0;
		bool bL3_just_pressed = bL3_down && !s_prevL3;
		s_prevL3 = bL3_down;

		// Are we moving the stick significantly forward?
		bool bMovingForward = pState->Gamepad.sThumbLY > (SHORT)(0.60f * 32767.0f);
		bool bStickReleased = pState->Gamepad.sThumbLY < (SHORT)(0.10f * 32767.0f);

		// Toggle logic
		bool bIsAiming = (pState->Gamepad.bLeftTrigger > 30) || (pState->Gamepad.bRightTrigger > 30) || 
						 (btn & (XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER));

		if (bIsAiming || bStickReleased)
		{
			// Cancel toggle if stick is released or player aims
			s_bSprintToggle = false;
		}
		else if (bMovingForward && bL3_just_pressed)
		{
			s_bSprintToggle = true;
		}

		// Apply the run button if the toggle is active
		if (s_bSprintToggle)
		{
			// We inject A button (which is default run/action in RE4)
			btn |= XINPUT_GAMEPAD_A;
		}
	}
	return result;
}

static FARPROC p_XInputGetState = nullptr;

static void HookXInputGetState()
{
	static const wchar_t* kXInputDlls[] = {
		L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll", nullptr
	};

	HMODULE hXInput = nullptr;
	for (int i = 0; kXInputDlls[i]; ++i)
	{
		hXInput = GetModuleHandleW(kXInputDlls[i]);
		if (hXInput)
			break;
	}

	if (!hXInput)
	{
		spd::log()->warn("[RunFix] No loaded XInput DLL found. Checking if ReShade wrap or system is lazy-loading...");
		// Fallback: try loading the most common ones just in case we are running early
		hXInput = LoadLibraryW(L"xinput1_3.dll");
		if (!hXInput) hXInput = LoadLibraryW(L"xinput1_4.dll");
	}

	if (hXInput)
	{
		FARPROC proc = Hook::GetProcAddress(hXInput, "XInputGetState");
		if (proc)
		{
			InterlockedExchangePointer((PVOID*)&p_XInputGetState, Hook::HotPatch(proc, "XInputGetState", MyXInputGetState));
			g_realXInputGetState = (PFN_XInputGetState)InterlockedCompareExchangePointer((PVOID*)&p_XInputGetState, nullptr, nullptr);
			spd::log()->info("[RunFix] XInputGetState API Hook installed successfully");
			return;
		}
	}
	
	spd::log()->warn("[RunFix] Failed to find or hook XInputGetState.");
}

void re4t::init::ControllerTweaks()
{
	// Aiming speed
	{
		auto pattern = hook::pattern("DD 05 ? ? ? ? DC F9 DD 05 ? ? ? ? DC FA D9 01 DE CB D9 45");
		ptrAimSpeedFldAddr = *pattern.count(1).get(0).get<uint32_t*>(2);
		struct AimSpeed
		{
			void operator()(injector::reg_pack& regs)
			{
				double aim_spd_val = *(double*)ptrAimSpeedFldAddr;

				if (re4t::cfg->bOverrideControllerSensitivity && isController())
					aim_spd_val /= re4t::cfg->fControllerSensitivity;

				_asm {fld aim_spd_val}
			}
		}; injector::MakeInline<AimSpeed>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(6));

		pattern = hook::pattern("DD 05 ? ? ? ? DC F9 DD 05 ? ? ? ? DC FA D9 01");
		injector::MakeInline<AimSpeed>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(6));

		if (re4t::cfg->bOverrideControllerSensitivity)
			spd::log()->info("{} -> Controller sensitivity changes applied", __FUNCTION__);
	}

	// Deadzone tweaks
	{

		// Nop the extra deadzones that were added for Xinput inside PadRead
		// No idea why this even exists since PadXinputRead also has deadzones for both sticks already. Oh well.
		if (re4t::cfg->bRemoveExtraXinputDeadzone)
		{
			auto pattern = hook::pattern("C6 46 ? ? 8A 46 ? 3A C1 7D ? 81 4E ? ? ? ? ? EB"); // RS X
			injector::MakeNOP(pattern.count(1).get(0).get<uint32_t>(0), 4, true);

			pattern = hook::pattern("C6 46 ? ? A1 ? ? ? ? 80 78 ? ? 75 ? F6 05"); // RS Y
			injector::MakeNOP(pattern.count(1).get(0).get<uint32_t>(0), 4, true);
		}

		// Get deadzone pointers from PadXinputRead
		auto pattern = hook::pattern("0F B7 0D ? ? ? ? 51 52 E8 ? ? ? ? 0F B7 4E ? D9 5E");
		g_XInputDeadzone_LS = (int*)*pattern.count(1).get(0).get<uint32_t>(3);

		pattern = hook::pattern("0F B7 05 ? ? ? ? 50 51 E8 ? ? ? ? 0F B7 46 ? D9 5E");
		g_XInputDeadzone_RS = (int*)*pattern.count(1).get(0).get<uint32_t>(3);

		// Capture the pre-deadzone values of the joystick inputs
		pattern = hook::pattern("0F B7 ? ? ? ? ? 0F B7 46 BC 52");
		struct StoreRawAnalog
		{
			void operator()(injector::reg_pack& regs)
			{
				RawAnalogLX = *(int16_t*)(regs.esi - 0x44);
				RawAnalogLY = *(int16_t*)(regs.esi - 0x42);
				//RawAnalogRX = *(int16_t*)(regs.esi - 0x40);
				//RawAnalogRY = *(int16_t*)(regs.esi - 0x3E);
				// Code we overwrote
				regs.edx = *g_XInputDeadzone_LS;

				// Try JOY_A injection at this EARLY point (before deadzone write, possibly before key translation).
				// If key translation reads JOY.on_14 AFTER StoreRawAnalog fires, the injection will produce KEY_RUN.
				if (JoyPtr())
				{
					JOY* joy = JoyPtr();
					float stickY = (float)RawAnalogLY / 32767.0f;
					bool bFwd  = (stickY > 0.85f);
					bool bWantRun = ((uint32_t)joy->on_14  & (uint32_t)JOY_BTN::JOY_B) || bFwd;
					bool bWantTrg = ((uint32_t)joy->trg_18 & (uint32_t)JOY_BTN::JOY_B);
					static bool s_prevFwd = false;
					if (bFwd && !s_prevFwd) bWantTrg = true;
					s_prevFwd = bFwd;

					if (bWantRun)
						joy->on_14  = (JOY_BTN)((uint32_t)joy->on_14  | (uint32_t)JOY_BTN::JOY_A);
					if (bWantTrg)
						joy->trg_18 = (JOY_BTN)((uint32_t)joy->trg_18 | (uint32_t)JOY_BTN::JOY_A);

					// Log on B first-press: print key_btn_on BEFORE any of our later hooks have a chance to modify it
					if ((uint32_t)joy->trg_18 & (uint32_t)JOY_BTN::JOY_B)
						spd::log()->info("[StoreRaw] B trg  on14={:#010x} key_on={:#010x}",
							(uint32_t)joy->on_14,
							ptrKey_btn_on ? *(uint32_t*)ptrKey_btn_on : 0u);
				}
			}
			
		}; injector::MakeInline<StoreRawAnalog>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(7));



		// Get pointers to the floats sub_964490 use for checking if the sticks are moving.
		// (Are these the origins of the AnalogR*_ and AnalogL*_ values?)
		pattern = hook::pattern("D9 81 ? ? ? ? D9 81 ? ? ? ? DA E9 DF E0 F6 C4 ? 7A ? D9 81 ? ? ? ? D9");
		fAnalogLX = (float*)*pattern.count(3).get(0).get<uint32_t>(2);
		fAnalogLY = fAnalogLX + 1;
		fAnalogRX = fAnalogLY + 1;
		fAnalogRY = fAnalogRX + 1;

		// Write new deadzone value right before they're loaded.
		pattern = hook::pattern("89 56 ? 89 46 ? 8B 0D ? ? ? ? F7 81 ? ? ? ? ? ? ? ? 0F");
		struct PadXinputReadDZwrite
		{
			void operator()(injector::reg_pack& regs)
			{
				*(uint32_t*)(regs.esi - 0x44) = regs.edx;
				*(uint32_t*)(regs.esi - 0x40) = regs.eax;

				if (re4t::cfg->bOverrideXinputDeadzone)
				{
					*g_XInputDeadzone_LS = (int)(re4t::cfg->fXinputDeadzone * iDefaultXIDeadzone_LS);
					*g_XInputDeadzone_RS = (int)(re4t::cfg->fXinputDeadzone * iDefaultXIDeadzone_RS);
				}
				else
				{
					*g_XInputDeadzone_LS = iDefaultXIDeadzone_LS;
					*g_XInputDeadzone_RS = iDefaultXIDeadzone_RS;
				}

				// Alias JOY_B -> JOY_A so the game's own A-button run logic triggers naturally.
				// Also alias full-forward stick -> JOY_A for original-RE4-style auto-run.
				// We work at the JOY struct level so ALL game code (key translation, move FSM)
				// sees A as pressed whenever B or full stick is detected.
				if (JoyPtr())
				{
					JOY* joy = JoyPtr();

					// Rising-edge tracker for stick forward
					static bool s_prevStickFwd = false;
					float stickY = (float)RawAnalogLY / 32767.0f;
					bool bStickFwd  = (stickY > 0.85f);
					bool bStickEdge = bStickFwd && !s_prevStickFwd;
					s_prevStickFwd = bStickFwd;

					bool bAlias_on  = ((uint32_t)joy->on_14  & (uint32_t)JOY_BTN::JOY_B) || bStickFwd;
					bool bAlias_trg = ((uint32_t)joy->trg_18 & (uint32_t)JOY_BTN::JOY_B) || bStickEdge;

					if (bAlias_on)
						joy->on_14  = (JOY_BTN)((uint32_t)joy->on_14  | (uint32_t)JOY_BTN::JOY_A);
					if (bAlias_trg)
						joy->trg_18 = (JOY_BTN)((uint32_t)joy->trg_18 | (uint32_t)JOY_BTN::JOY_A);

					// Log on first B press frame for diagnostics
					if ((uint32_t)joy->trg_18 & (uint32_t)JOY_BTN::JOY_B)
						spd::log()->info("[DZwrite] B just pressed -> on14={:#010x} trg18={:#010x} stickY={:.3f}  key_on={:#010x}  key_trg={:#010x}",
							(uint32_t)joy->on_14, (uint32_t)joy->trg_18, stickY,
							ptrKey_btn_on ? *(uint32_t*)ptrKey_btn_on : 0u,
							ptrKey_btn_trg ? *(uint32_t*)ptrKey_btn_trg : 0u);
				}
			}
		}; injector::MakeInline<PadXinputReadDZwrite>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(6));
		
		// This function (sub_964490) is responsible for updating the game's iLastUsedController variable. For Xinput, it seems to be just checking if the
		// floats aren't 0 before assuming a controller is being used, and writing Xinput as iLastUsedController.
		// OverrideXinputDeadzone revealed that, even in the vanilla game, this can cause false positives if the analog sticks have more than 0.1% of drift in any direction.
		// We add a bit of tolerance here to, hopefully, get rid of any false positives.
		auto pattern_begin = hook::pattern("75 71 D9 81 ? ? ? ? D9 81 ? ? ? ? DA E9 DF E0 F6 C4 ? 7A ? D9 81");
		auto pattern_end = hook::pattern("7A ? 83 C1 ? 81 F9 ? ? ? ? 0F 8C ? ? ? ? 8B 4D");
		struct LastUsedDeviceHook
		{
			void operator()(injector::reg_pack& regs)
			{
				float fDeadZone = 0.40f;
				bool bShouldUpdate = false;

				bShouldUpdate |= ((*fAnalogLX <= -fDeadZone) || (*fAnalogLX >= fDeadZone));
				bShouldUpdate |= ((*fAnalogLY <= -fDeadZone) || (*fAnalogLY >= fDeadZone));
				bShouldUpdate |= ((*fAnalogRX <= -fDeadZone) || (*fAnalogRX >= fDeadZone));
				bShouldUpdate |= ((*fAnalogRY <= -fDeadZone) || (*fAnalogRY >= fDeadZone));

				// Set PF if we want the input device to be updated to Xinput
				if (bShouldUpdate)
					regs.ef |= (1 << regs.parity_flag);
				else
					regs.ef &= ~(1 << regs.parity_flag);

				// Write KEY_RUN directly into game's key_btn_on memory.
				// This runs every frame in the input processing phase, so the movement
				// code that decides walk->run transition will see our KEY_RUN bit.
				if (ptrKey_btn_on && JoyPtr())
				{
					JOY* joy = JoyPtr();
					bool bWantRun = false;

					// Button B held (JOY_B = 0x200)
					if ((uint32_t)joy->on_14 & (uint32_t)JOY_BTN::JOY_B)
						bWantRun = true;

					// Left stick fully forward (positive Y = forward)
					float stickY = (float)RawAnalogLY / 32767.0f;
					if (stickY > 0.85f)
						bWantRun = true;

					if (bWantRun)
						*(uint32_t*)(ptrKey_btn_on) |= (uint32_t)KEY_BTN::KEY_RUN;
				}
			}
		}; injector::MakeInline<LastUsedDeviceHook>(pattern_begin.count(1).get(0).get<uint32_t>(2), pattern_end.count(1).get(0).get<uint32_t>(0));

		spd::log()->info("{} -> XInput deadzone changes applied", __FUNCTION__);
	}

	// Smooth analog turning, similar to RE5's type A/B controls
	{
		// pl_R1_Walk
		auto pattern = hook::pattern("8B C1 83 E0 04 33 D2 0B C2 74 ? 8B ? ? ? ? ? D9");
		static const float LXDeadZone = 0.30f;
		static const float cPlayer__SPEED_WALK_TURN = 0.04188790545f; // game calcs this on startup, always seems to be same value
		struct WalkTurnHook
		{
			void operator()(injector::reg_pack& regs)
			{
				if (isController() && re4t::cfg->bSmoothAnalogTurning)
				{
					float deltaAnalogLX = RawAnalogLX / 32767.0f; // use RawAnalog so we can establish a deadzone independent of Xinput override
					if (abs(deltaAnalogLX) > LXDeadZone)
					{
						float turnSpeed = 1.4f * cPlayer__SPEED_WALK_TURN * std::min((abs(deltaAnalogLX) - LXDeadZone) / (1.0f - LXDeadZone - .10f), 1.0f);

						if (deltaAnalogLX > 0.0f)
							PlayerPtr()->ang_A0.y -= GlobalPtr()->deltaTime_70 * turnSpeed;
						else
							PlayerPtr()->ang_A0.y += GlobalPtr()->deltaTime_70 * turnSpeed;
					}
				}
				else if ((Key_btn_on() & (uint64_t)KEY_BTN::KEY_RIGHT) == (uint64_t)KEY_BTN::KEY_RIGHT)
				{
					PlayerPtr()->ang_A0.y -= GlobalPtr()->deltaTime_70 * cPlayer__SPEED_WALK_TURN;
				}
				else if ((Key_btn_on() & (uint64_t)KEY_BTN::KEY_LEFT) == (uint64_t)KEY_BTN::KEY_LEFT)
				{
					PlayerPtr()->ang_A0.y += GlobalPtr()->deltaTime_70 * cPlayer__SPEED_WALK_TURN;
				}
			}
		}; injector::MakeInline<WalkTurnHook>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(82));

		// pl_R1_Run
		pattern = hook::pattern("8B C1 83 E0 04 33 D2 0B C2 74 ? D9 86 A4 00 00 00 8B ? ? ? ? ? D9");
		static const float cPlayer__SPEED_RUN_TURN = cPlayer__SPEED_WALK_TURN; // calculation is identical to walk turn
		static const float pl_speed2_xxx_1216 = 1.1f;
		struct RunTurnHook
		{
			void operator()(injector::reg_pack& regs)
			{
				if (isController() && re4t::cfg->bSmoothAnalogTurning)
				{
					float deltaAnalogLX = RawAnalogLX / 32767.0f;
					if (abs(deltaAnalogLX) > LXDeadZone)
					{
						float turnSpeed = 1.4f * cPlayer__SPEED_RUN_TURN *  std::min((abs(deltaAnalogLX) - LXDeadZone) / (1.0f - LXDeadZone - .10f), 1.0f) * pl_speed2_xxx_1216;

						if (deltaAnalogLX > 0.0f)
							PlayerPtr()->ang_A0.y -= GlobalPtr()->deltaTime_70 * turnSpeed;
						else
							PlayerPtr()->ang_A0.y += GlobalPtr()->deltaTime_70 * turnSpeed;
}
				}
				else if ((Key_btn_on() & (uint64_t)KEY_BTN::KEY_RIGHT) == (uint64_t)KEY_BTN::KEY_RIGHT)
				{
					PlayerPtr()->ang_A0.y -= GlobalPtr()->deltaTime_70 * cPlayer__SPEED_RUN_TURN * pl_speed2_xxx_1216;
				}
				else if ((Key_btn_on() & (uint64_t)KEY_BTN::KEY_LEFT) == (uint64_t)KEY_BTN::KEY_LEFT)
				{
					PlayerPtr()->ang_A0.y += GlobalPtr()->deltaTime_70 * cPlayer__SPEED_RUN_TURN * pl_speed2_xxx_1216;
				}
			}
		}; injector::MakeInline<RunTurnHook>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(83));

		// pl_R1_Back
		// FrameRateFixes: Fix character backwards turning speed
		pattern = hook::pattern("8B C1 83 E0 04 33 D2 0B C2 74 ? D9 86 A4 00 00 00 D8");
		struct WalkTurnHookNoDeadzone
		{
			void operator()(injector::reg_pack& regs)
			{
				if (isController() && re4t::cfg->bSmoothAnalogTurning)
				{
					float deltaAnalogLX = RawAnalogLX / 32767.0f;
					float turnSpeed = 1.4f * cPlayer__SPEED_WALK_TURN * std::min((deltaAnalogLX / (1.0f - .10f)), 1.0f);

					PlayerPtr()->ang_A0.y -= GlobalPtr()->deltaTime_70 * turnSpeed;
				}
				else if ((Key_btn_on() & (uint64_t)KEY_BTN::KEY_RIGHT) == (uint64_t)KEY_BTN::KEY_RIGHT)
				{
					float deltaTime = re4t::cfg->bFixTurningSpeed ? GlobalPtr()->deltaTime_70 : 1.0f;
					PlayerPtr()->ang_A0.y -= deltaTime * cPlayer__SPEED_WALK_TURN;
				}
				else if ((Key_btn_on() & (uint64_t)KEY_BTN::KEY_LEFT) == (uint64_t)KEY_BTN::KEY_LEFT)
				{
					float deltaTime = re4t::cfg->bFixTurningSpeed ? GlobalPtr()->deltaTime_70 : 1.0f;
					PlayerPtr()->ang_A0.y += deltaTime * cPlayer__SPEED_WALK_TURN;
				}
			}
		}; injector::MakeInline<WalkTurnHookNoDeadzone>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(62));

		// pl_R1_KlauserAttack
		pattern = hook::pattern("8B ? ? ? ? ? 8B C1 83 E0 04 33 D2 33 DB");
		injector::MakeInline<WalkTurnHookNoDeadzone>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(72));
	}



	// Fix joyFireOn bug with type III controls
	// When using type III config, knocking an enemy into a vulnerable state while in melee range with them interrupts your gunfire until you release the trigger
	// We just need to update joyFireOn's existing check for type II controls to check for type III controls as well
	{
		auto pattern = hook::pattern("8B ? ? ? ? ? 38 41 ? 74");
		struct joyFireOn_TypeIIIFix
		{
			void operator()(injector::reg_pack& regs)
			{
				if (SystemSavePtr()->pad_type_B == keyConfigTypes::TypeII || SystemSavePtr()->pad_type_B == keyConfigTypes::TypeIII)
					regs.ef |= (1 << regs.zero_flag);
				else
					regs.ef &= ~(1 << regs.zero_flag);
			}
		}; injector::MakeInline<joyFireOn_TypeIIIFix>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(9));
	}

	// Hook the key_btn_on READ (unique pattern "A1... 33 C9 83 E0 ? 83 3D").
	// Injects KEY_RUN into eax right after the read, so all downstream checks see it.
	{
		auto pattern = hook::pattern("A1 ? ? ? ? 33 C9 83 E0 ? 83 3D");
		struct KeyBtnOnTransitionHook
		{
			void operator()(injector::reg_pack& regs)
			{
				regs.eax = *(uint32_t*)(ptrKey_btn_on); // replicate A1
				if (isController() && JoyPtr())
				{
					JOY* joy = JoyPtr();
					bool bWantRun = ((uint32_t)joy->on_14 & (uint32_t)JOY_BTN::JOY_B)
						|| ((float)RawAnalogLY / 32767.0f > 0.85f);
					if (bWantRun)
						regs.eax |= (uint32_t)KEY_BTN::KEY_RUN;
				}
			}
		}; injector::MakeInline<KeyBtnOnTransitionHook>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(5));
		uint8_t keyOnMask = *pattern.count(1).get(0).get<uint8_t>(9); // byte after "83 E0" is the AND mask
		spd::log()->info("{} -> KeyBtnOnTransitionHook (on) applied, AND mask after read = 0x{:02X}", __FUNCTION__, keyOnMask);
	}

	// Hook the key_btn_trg READ (unique pattern "A1... 25 ... 0B C1 74 ? 88 0D").
	// key_btn_trg has bits set only on the FIRST frame a key is pressed.
	// The walk-to-run TRANSITION likely checks key_btn_trg & KEY_RUN.
	// Inject KEY_RUN here too so the transition fires when B is first pressed
	// OR when the stick first crosses the run threshold.
	{
		auto pattern = hook::pattern("A1 ? ? ? ? 25 ? ? ? ? 0B C1 74 ? 88 0D");
		struct KeyBtnTrgTransitionHook
		{
			void operator()(injector::reg_pack& regs)
			{
				regs.eax = *(uint32_t*)(ptrKey_btn_trg); // replicate A1

				// DEBUG: log every 90 calls
				static int s_dbgCtr = 0;
				if (++s_dbgCtr >= 90)
				{
					s_dbgCtr = 0;
					JOY* joy = JoyPtr();
					spd::log()->info("[TrgHook] eax={:#010x}  trg18={:#010x}  on14={:#010x}  RawLY={}  isCtrl={}",
						regs.eax,
						joy ? (uint32_t)joy->trg_18 : 0u,
						joy ? (uint32_t)joy->on_14 : 0u,
						RawAnalogLY,
						isController() ? 1 : 0);
				}

				if (isController() && JoyPtr())
				{
					JOY* joy = JoyPtr();
					// Use trg_18 so we only fire KEY_RUN on the FIRST frame B is pressed
					bool bWantRunTrg = ((uint32_t)joy->trg_18 & (uint32_t)JOY_BTN::JOY_B);
					// For stick: detect first crossing of 0.85 threshold (rising edge)
					static bool s_wasStickForward = false;
					float stickY = (float)RawAnalogLY / 32767.0f;
					bool bStickForward = (stickY > 0.85f);
					if (bStickForward && !s_wasStickForward)
						bWantRunTrg = true;
					s_wasStickForward = bStickForward;

					if (bWantRunTrg)
					{
						regs.eax |= (uint32_t)KEY_BTN::KEY_RUN;
						spd::log()->info("[TrgHook] INJECTED KEY_RUN  trg18={:#010x}  stickY={:.3f}  eax_after={:#010x}",
							(uint32_t)joy->trg_18, stickY, regs.eax);
					}
				}
			}
		}; injector::MakeInline<KeyBtnTrgTransitionHook>(pattern.count(1).get(0).get<uint32_t>(0), pattern.count(1).get(0).get<uint32_t>(5));
		spd::log()->info("{} -> KeyBtnTrgTransitionHook (trg) applied", __FUNCTION__);
	}

	// IAT hook: alias B (and full-forward stick) → A at XInput level, before any game processing
	HookXInputGetState();
}