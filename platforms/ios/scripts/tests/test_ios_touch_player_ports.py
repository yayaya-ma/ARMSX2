"""Touch pad player and controller port swap (iOS parity with Android).

Android ARMSX2 ships "Touch controls play as" (Player 1 / Player 2) and
controller-to-player-slot assignment. iOS hardcoded the virtual pad to
Port 1 and the first controller to Player 1, so games with a Player 2
side (beatmania / IIDX single play) could not be played on the 2P side
with touch controls or a single controller. These tests pin the iOS
implementation: the touch port is fixed at boot after Port 2 is plugged
in, the swap exchanges only the two normal ports, and touch-preservation
follows the touch pad's player instead of assuming Player 1.
"""

import unittest

from ios_source import RUNTIME_DIR, read, swift, without_comments, block


class TouchPadPortIsBootFixed(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.input_mm = without_comments(read(RUNTIME_DIR / "GamepadInput.mm"))
        cls.apply = block(cls.input_mm, "void ARMSX2ApplyIOSMultitapConfig")

    def test_settings_are_read(self):
        self.assertIn('"TouchPadPlayer"', self.apply)
        self.assertIn('"SwapControllerPorts"', self.apply)

    def test_touch_port_resets_before_plugging_in_port_2(self):
        reset = self.apply.index("s_touchPadPort.store(0")
        ensure = self.apply.index("ARMSX2EnsureIOSPadType(1)")
        move = self.apply.index("s_touchPadPort.store(1")
        self.assertLess(reset, ensure, "touch port must reset to Player 1 first")
        self.assertLess(ensure, move, "touch may only move to Player 2 after Port 2 exists")

    def test_port_2_plugged_in_for_touch_or_swap(self):
        self.assertIn("touch_is_p2 || swap_active", self.apply)


class SwapExchangesNormalPortsOnly(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.input_mm = without_comments(read(RUNTIME_DIR / "GamepadInput.mm"))

    def test_swap_active_excludes_multitap(self):
        swap_active = block(self.input_mm, "static bool ARMSX2IOSSwapActive")
        self.assertIn("!ARMSX2IOSMapsPort1Multitap(mode)", swap_active)
        self.assertIn("!ARMSX2IOSMapsPort2Multitap(mode)", swap_active)

    def test_slot_mapping_flips_only_normal_ports(self):
        slot_fn = block(self.input_mm, "unsigned int ARMSX2PadSlotForGamepadIndex")
        self.assertIn("slot <= 1 && ARMSX2IOSSwapActive(mode)", slot_fn)
        self.assertIn("slot = 1 - slot", slot_fn)

    def test_rumble_mapping_inverts_the_swap(self):
        index_fn = block(self.input_mm, "static int ARMSX2GamepadIndexForPadSlot")
        self.assertIn("1 - pad_index", index_fn)


class TouchRoutingFollowsTouchPlayer(unittest.TestCase):
    def test_bridge_writes_to_touch_port(self):
        bridge = without_comments(read(RUNTIME_DIR.parent / "Bridge" / "ARMSX2Bridge+Input.mm"))
        self.assertNotIn("Pad::GetPad(0, 0)", bridge)
        self.assertEqual(bridge.count("ARMSX2TouchPadPort()"), 6)

    def test_physical_input_preserves_touch_on_its_own_pad(self):
        host = without_comments(read(RUNTIME_DIR / "HostImpls.mm"))
        self.assertIn("pad_slot == ARMSX2TouchPadUnifiedSlot()", host)
        self.assertNotIn("gamepad_pad, gamepad_index == 0", host)

    def test_disconnect_pressure_preserve_follows_touch_player(self):
        refresh = without_comments(read(RUNTIME_DIR / "GamepadRefresh.mm"))
        self.assertIn("pad_slot == ARMSX2TouchPadUnifiedSlot() && g_touchPadState[pressure]", refresh)


class SettingsAndUI(unittest.TestCase):
    def test_setting_keys_exist(self):
        controller = read(swift("SettingsStore+Controller.swift"))
        self.assertIn('key: "TouchPadPlayer"', controller)
        self.assertIn('key: "SwapControllerPorts"', controller)

    def test_virtual_pad_picker_exists(self):
        view = read(swift("VirtualPadSettingsView.swift"))
        self.assertIn('"Virtual Pad Plays As"', view)
        self.assertIn("touchPadPlayer", view)

    def test_swap_toggle_exists(self):
        view = read(swift("GamepadSettingsView.swift"))
        self.assertIn('"Swap Player 1 and Player 2 Controllers"', view)
        self.assertIn("swapControllerPorts", view)

    def test_auto_hide_only_for_same_player_controller(self):
        screen = without_comments(read(swift("GameScreenView.swift")))
        self.assertIn("controllerOnTouchPlayerConnected", screen)
        visible = block(screen, "private var effectiveVirtualPadVisible")
        self.assertIn("!controllerOnTouchPlayerConnected", visible)
        self.assertNotIn("!externalControllerConnected", visible)


if __name__ == "__main__":
    unittest.main()
