// ARMSX2Bridge+Input.mm — pad, sticks, macros, rumble and button mapping
// SPDX-License-Identifier: GPL-3.0+

#import "ARMSX2BridgeInternal.h"
#import <GameController/GameController.h>
#import <MetalKit/MetalKit.h>

// Xcode names the generated Swift bridge header after the Swift module.
#import "ARMSX2iOS-Swift.h"

#include <SDL3/SDL.h>

#include "SIO/Pad/Pad.h"
#include "SIO/Pad/PadDualshock2.h"
#include "Config.h"
#include "USB/USB.h"
#include "VMManager.h"

#include "IOSRuntime.h"

namespace
{
    // GenericInputBinding -> DualShock 2 input. Buttons report a pressure byte
    // (0-255); stick directions report an effective 0..1 float.
    u32 ARMSX2DS2InputForGeneric(GenericInputBinding generic, bool* is_stick)
    {
        *is_stick = false;
        using In = PadDualshock2::Inputs;
        switch (generic)
        {
            case GenericInputBinding::DPadUp: return In::PAD_UP;
            case GenericInputBinding::DPadDown: return In::PAD_DOWN;
            case GenericInputBinding::DPadLeft: return In::PAD_LEFT;
            case GenericInputBinding::DPadRight: return In::PAD_RIGHT;
            case GenericInputBinding::Cross: return In::PAD_CROSS;
            case GenericInputBinding::Circle: return In::PAD_CIRCLE;
            case GenericInputBinding::Square: return In::PAD_SQUARE;
            case GenericInputBinding::Triangle: return In::PAD_TRIANGLE;
            case GenericInputBinding::Select: return In::PAD_SELECT;
            case GenericInputBinding::Start: return In::PAD_START;
            case GenericInputBinding::L1: return In::PAD_L1;
            case GenericInputBinding::L2: return In::PAD_L2;
            case GenericInputBinding::R1: return In::PAD_R1;
            case GenericInputBinding::R2: return In::PAD_R2;
            case GenericInputBinding::L3: return In::PAD_L3;
            case GenericInputBinding::R3: return In::PAD_R3;
            case GenericInputBinding::LeftStickUp: *is_stick = true; return In::PAD_L_UP;
            case GenericInputBinding::LeftStickDown: *is_stick = true; return In::PAD_L_DOWN;
            case GenericInputBinding::LeftStickLeft: *is_stick = true; return In::PAD_L_LEFT;
            case GenericInputBinding::LeftStickRight: *is_stick = true; return In::PAD_L_RIGHT;
            case GenericInputBinding::RightStickUp: *is_stick = true; return In::PAD_R_UP;
            case GenericInputBinding::RightStickDown: *is_stick = true; return In::PAD_R_DOWN;
            case GenericInputBinding::RightStickLeft: *is_stick = true; return In::PAD_R_LEFT;
            case GenericInputBinding::RightStickRight: *is_stick = true; return In::PAD_R_RIGHT;
            default: return static_cast<u32>(-1);
        }
    }
} // namespace

// Mirrors a pad's current state onto the USB device attached to the same
// port, the iOS counterpart of Android's "USB device <- pad bridge"
// (native-lib.cpp). iOS has no InputManager bindings for USB devices to
// consume, so an attached device would otherwise never see a button press.
// The bridge is stateless: the attached device's own Bindings() say which
// generic input each bind wants, so any device with generic mappings (the
// SEGA Seamic above all) is driven by the pad the player already uses, and
// with nothing attached GetDeviceBindings() is empty and this is a no-op.
void ARMSX2MirrorPadToUSB(unsigned int port, PadBase* pad)
{
    if (!pad || port >= USB::NUM_PORTS || !VMManager::HasValidVM())
        return;

    for (const InputBindingInfo& bi : USB::GetDeviceBindings(port))
    {
        if (bi.generic_mapping == GenericInputBinding::Unknown)
            continue;
        if (bi.bind_type != InputBindingInfo::Type::Button &&
            bi.bind_type != InputBindingInfo::Type::HalfAxis)
            continue;

        bool is_stick = false;
        const u32 input = ARMSX2DS2InputForGeneric(bi.generic_mapping, &is_stick);
        if (input == static_cast<u32>(-1))
            continue;

        // Half-axis binds (the Seamic's stick) expect a 0..1 magnitude per
        // direction, like InputManager feeds them on desktop. GetEffectiveInput
        // is signed (-1..0 for the up/left halves), so take the magnitude;
        // feeding the signed value would clamp up/left to a permanent zero.
        const float value = is_stick ? std::abs(pad->GetEffectiveInput(input)) : (pad->GetRawInput(input) / 255.0f);
        USB::SetDeviceBindValue(port, bi.bind_index, value);
    }
}

@implementation ARMSX2Bridge (Input)

+ (void)setPadButton:(ARMSX2PadButton)button pressed:(BOOL)pressed {
    // The virtual pad plays as Player 1, or Player 2 when Settings > Virtual
    // Pad > Virtual Pad Plays As is set to Player 2 (fixed at boot).
    auto* pad = static_cast<PadDualshock2*>(Pad::GetPad(static_cast<u8>(ARMSX2TouchPadPort()), 0));
    if (!pad) return;

    static const u32 buttonMap[] = {
        PadDualshock2::Inputs::PAD_UP,       // Up
        PadDualshock2::Inputs::PAD_DOWN,     // Down
        PadDualshock2::Inputs::PAD_LEFT,     // Left
        PadDualshock2::Inputs::PAD_RIGHT,    // Right
        PadDualshock2::Inputs::PAD_CROSS,    // Cross
        PadDualshock2::Inputs::PAD_CIRCLE,   // Circle
        PadDualshock2::Inputs::PAD_SQUARE,   // Square
        PadDualshock2::Inputs::PAD_TRIANGLE, // Triangle
        PadDualshock2::Inputs::PAD_L1,       // L1
        PadDualshock2::Inputs::PAD_R1,       // R1
        PadDualshock2::Inputs::PAD_L2,       // L2
        PadDualshock2::Inputs::PAD_R2,       // R2
        PadDualshock2::Inputs::PAD_START,    // Start
        PadDualshock2::Inputs::PAD_SELECT,   // Select
        PadDualshock2::Inputs::PAD_L3,       // L3
        PadDualshock2::Inputs::PAD_R3,       // R3
        PadDualshock2::Inputs::PAD_PRESSURE, // Pressure
    };

    if ((int)button < (int)(sizeof(buttonMap)/sizeof(buttonMap[0]))) {
        u32 idx = buttonMap[(int)button];
        if (idx != PadDualshock2::Inputs::PAD_PRESSURE || (pad->GetRawInput(idx) != 0) != pressed)
            pad->Set(idx, pressed ? 1.0f : 0.0f);
        // Update touch state so PumpMessagesOnCPUThread doesn't override
        if (idx < 64) g_touchPadState[idx] = pressed;
    }

    // An attached USB device (e.g. the Seamic) reads its buttons from the
    // same pad state; forward the press it just landed.
    ARMSX2MirrorPadToUSB(static_cast<unsigned int>(ARMSX2TouchPadPort()), pad);
}

+ (void)setLeftStickX:(float)x Y:(float)y {
    // The virtual pad plays as Player 1, or Player 2 when Settings > Virtual
    // Pad > Virtual Pad Plays As is set to Player 2 (fixed at boot).
    auto* pad = static_cast<PadDualshock2*>(Pad::GetPad(static_cast<u8>(ARMSX2TouchPadPort()), 0));
    if (!pad) return;
    // Convert axis (-1..+1) to individual direction values (0..1)
    const float right = x > 0 ? x : 0.0f;
    const float left = x < 0 ? -x : 0.0f;
    const float down = y > 0 ? y : 0.0f;
    const float up = y < 0 ? -y : 0.0f;
    pad->Set(PadDualshock2::Inputs::PAD_L_RIGHT, right);
    pad->Set(PadDualshock2::Inputs::PAD_L_LEFT, left);
    pad->Set(PadDualshock2::Inputs::PAD_L_DOWN, down);
    pad->Set(PadDualshock2::Inputs::PAD_L_UP, up);
    g_touchPadState[PadDualshock2::Inputs::PAD_L_RIGHT] = right > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_L_LEFT] = left > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_L_DOWN] = down > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_L_UP] = up > 0.01f;
    ARMSX2MirrorPadToUSB(static_cast<unsigned int>(ARMSX2TouchPadPort()), pad);
}

+ (void)setRightStickX:(float)x Y:(float)y {
    // The virtual pad plays as Player 1, or Player 2 when Settings > Virtual
    // Pad > Virtual Pad Plays As is set to Player 2 (fixed at boot).
    auto* pad = static_cast<PadDualshock2*>(Pad::GetPad(static_cast<u8>(ARMSX2TouchPadPort()), 0));
    if (!pad) return;
    const float right = x > 0 ? x : 0.0f;
    const float left = x < 0 ? -x : 0.0f;
    const float down = y > 0 ? y : 0.0f;
    const float up = y < 0 ? -y : 0.0f;
    pad->Set(PadDualshock2::Inputs::PAD_R_RIGHT, right);
    pad->Set(PadDualshock2::Inputs::PAD_R_LEFT, left);
    pad->Set(PadDualshock2::Inputs::PAD_R_DOWN, down);
    pad->Set(PadDualshock2::Inputs::PAD_R_UP, up);
    g_touchPadState[PadDualshock2::Inputs::PAD_R_RIGHT] = right > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_R_LEFT] = left > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_R_DOWN] = down > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_R_UP] = up > 0.01f;
    ARMSX2MirrorPadToUSB(static_cast<unsigned int>(ARMSX2TouchPadPort()), pad);
}

+ (void)configureControllerMacroInputMask:(uint32_t)inputMask
                             modifierMask:(uint32_t)modifierMask {
    ARMSX2ConfigureControllerMacroInput(inputMask, modifierMask);
}

+ (void)consumeControllerMacroInputMask:(uint32_t)inputMask {
    ARMSX2ConsumeControllerMacroInput(inputMask);
}

+ (void)triggerDeviceHapticLarge:(NSUInteger)large small:(NSUInteger)small {
    if (VMManager::IsEmulationOnlyMode())
        return;

    // GameEventHaptics is @MainActor-isolated; dispatch to the main queue.
    dispatch_async(dispatch_get_main_queue(), ^{
        [SwiftUIHost triggerDeviceHapticWithLarge:large small:small];
    });
}

+ (void)testControllerRumble {
    ARMSX2_iOSTestGamepadRumble();
}

+ (void)setRuntimeHapticFeedback:(BOOL)enabled {
    ARMSX2SetHapticFeedbackEnabled(enabled);
}

// Gamepad button mapping
+ (void)startButtonCapture {
    s_capturedButton.store(-1);
    s_captureMode.store(true);
}

+ (void)stopButtonCapture {
    s_captureMode.store(false);
}

// Poll SDL gamepad from main thread (for settings screen when VM is not running)
+ (void)pollGamepadForCapture {
    if (!s_captureMode.load()) return;
    SDL_UpdateGamepads();
    // Keep gamepad open across polls to avoid open/close overhead
    static SDL_Gamepad* s_settingsGP = nullptr;
    if (!s_settingsGP) {
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        if (ids && count > 0) s_settingsGP = SDL_OpenGamepad(ids[0]);
        SDL_free(ids);
    }
    if (!s_settingsGP) return;
    if (!SDL_GamepadConnected(s_settingsGP)) {
        SDL_CloseGamepad(s_settingsGP);
        s_settingsGP = nullptr;
        return;
    }
    // SDL_PumpEvents required for GCController input to be processed
    SDL_PumpEvents();
    SDL_UpdateGamepads();
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; b++) {
        if (SDL_GetGamepadButton(s_settingsGP, (SDL_GamepadButton)b)) {
            s_capturedButton.store(b);
            break;
        }
    }
}

+ (int)capturedButton {
    return s_capturedButton.exchange(-1);
}

+ (void)setButtonMapping:(int)ps2Index toSDLButton:(int)sdlButton {
    if (ps2Index >= 0 && ps2Index < ARMSX2_GAMEPAD_MAPPING_COUNT) {
        s_buttonMap[ps2Index] = sdlButton;
        // Persist to INI
        if (ARMSX2HasBaseSettings()) {
            char key[32];
            snprintf(key, sizeof(key), "Button%d", ps2Index);
            Host::SetBaseIntSettingValue("ARMSX2iOS/GamepadMapping", key, sdlButton);
            Host::CommitBaseSettingChanges();
        }
    }
}

+ (int)getButtonMapping:(int)ps2Index {
    if (ps2Index >= 0 && ps2Index < ARMSX2_GAMEPAD_MAPPING_COUNT) return s_buttonMap[ps2Index];
    return -1;
}

+ (void)resetButtonMappings {
    std::copy_n(s_defaultMap, ARMSX2_GAMEPAD_MAPPING_COUNT, s_buttonMap);
    if (ARMSX2HasBaseSettings()) {
        ARMSX2EditBaseSettings([](SettingsInterface& si) { si.RemoveSection("ARMSX2iOS/GamepadMapping"); });
        Host::CommitBaseSettingChanges();
    }
}

@end
