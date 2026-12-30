// The device's own settings the system UI changes: volume (0…10) and brightness (1…8), kept in settings ("vol",
// "bright") and applied at boot.
#pragma once
#include <stdbool.h>

void fig_device_apply(void);
int fig_volume(void);
void fig_volume_set(int v);
/// The same without storing it (a slider being dragged: it stores on release).
void fig_volume_preview(int v);
void fig_mute_toggle(void);
int fig_brightness(void);
void fig_brightness_set(int v);
void fig_brightness_preview(int v);
/// The screen-off timer (Settings › Display › Screen off after): seconds with no touch or press before the screen
/// locks (10, 15, 30, 60, 300; 15 by default, as Wear; 0: never, the harness's scenarios unless they set "scr.off").
int fig_screen_off_after(void);
void fig_screen_off_after_set(int s);
/// Stay awake on USB (Settings › Display › Stay awake on USB): on, the screen-off timer doesn't run while USB power
/// is in (the AXP2101's VBUS good, also with a full battery); off by default.
bool fig_stay_awake_usb(void);
void fig_stay_awake_usb_set(bool on);

// the power menu (power.c) and the lock (os.c), for the OS's own code
bool fig_power_menu_up(void);
void fig_power_menu_close(void);
void fig_power_step(void);
