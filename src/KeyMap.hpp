#pragma once

#include <windows.h>

#include <string>

// Finds out which character a key pressed together with Alt types on the user's keyboard layout.
//
// FAR does not pass such keys on as they are. It names punctuation keys, which are letters on many
// national layouts, after the US keyboard: Alt+é on a Hungarian keyboard arrives as Alt+; and Alt+á as
// Alt+'. It also adds Shift in some cases, and both ű and í arrive as Alt+\.

namespace keymap {

// The US keyboard character FAR uses for a punctuation key, or 0 if the key is not one of those.
wchar_t UsCharForScanCode(WORD scanCode);

// The character the key types with the given layout, with or without Shift and never with Alt; 0 if none.
wchar_t CharForKey(UINT virtualKey, UINT scanCode, bool shift, HKL layout);

// True if FAR would report the pressed key as farChar, i.e. raw is the console event farChar comes from.
bool IsSourceOf(const KEY_EVENT_RECORD& raw, wchar_t farChar);

// The character for an Alt key that FAR reports as farChar. raw is the last key event from the console
// and may be null; it is used only if it belongs to farChar. shift is FAR's (unreliable) Shift state.
wchar_t ResolveAltChar(wchar_t farChar, bool shift, const KEY_EVENT_RECORD* raw, HKL layout);

}  // namespace keymap
