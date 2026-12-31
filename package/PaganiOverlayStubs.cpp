// SPDX-License-Identifier: BSD-2-Clause-Patent
// Link stubs for the weak-import hooks referenced by the device's
// phone-haptics-overlays.patch and phone-torch-overlay.patch.
//
// The optional PaganiHaptics / PaganiTorch drivers provide these symbols on
// boards that carry the matching /product/haptics and /product/camera nodes.
// The Y900 does not link those drivers, and neither call site runs unless its
// boot arguments are present (pagani-haptics-ios with pagani-haptics, or
// pagani-torch-ios with pagani-torch), which this board never passes.

extern "C" void pagani_haptics_ios_commit(int audio_visible, int tunings_visible)
{
    (void)audio_visible;
    (void)tunings_visible;
}

extern "C" void pagani_torch_ios_commit(int plugin_visible)
{
    (void)plugin_visible;
}
