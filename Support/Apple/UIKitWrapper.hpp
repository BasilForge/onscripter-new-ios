/**
 *  UIKitWrapper.hpp
 *  ONScripter-RU
 *
 *  Implements uikit-specific interfaces.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

bool backupDisable(const char *path);
bool openURL(const char *url);
// 60 while Low Power Mode is on or the phone runs hot (thermal state serious or
// worse), when iOS holds a ProMotion display at 60 Hz itself; otherwise 0, no cap.
int iosDisplayRateCapHz();

union SDL_Event;
using KeySender = void (*)(SDL_Event *);
void setupKeyboardHandling(KeySender s);
