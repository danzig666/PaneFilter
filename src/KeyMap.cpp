#include "KeyMap.hpp"

#include <cwchar>

namespace keymap {

namespace {

struct UsKey
{
	WORD ScanCode;
	wchar_t Char;
};

// The same table as GetMappedCharacter in FAR's keyboard.cpp. Scan codes 43 and 86 share a character.
const UsKey UsKeys[] =
{
	{12, L'-'}, {13, L'='}, {26, L'['}, {27, L']'}, {39, L';'}, {40, L'\''}, {41, L'`'},
	{43, L'\\'}, {51, L','}, {52, L'.'}, {53, L'/'}, {86, L'\\'},
};

// FAR replaces the character of a shifted key with the one of the US keyboard.
wchar_t UndoUsShift(wchar_t ch)
{
	static const wchar_t Shifted[] = L")!@#$%^&*(~_+|{}:\"<>?";
	static const wchar_t Plain[] = L"0123456789`-=\\[];',./";
	const wchar_t* found = ch ? wcschr(Shifted, ch) : nullptr;
	return found ? Plain[found - Shifted] : ch;
}

bool IsAsciiLetter(wchar_t ch)
{
	return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
}

bool IsDigit(wchar_t ch)
{
	return ch >= L'0' && ch <= L'9';
}

bool IsOemKey(WORD virtualKey)
{
	return (virtualKey >= VK_OEM_1 && virtualKey <= VK_OEM_3) || (virtualKey >= VK_OEM_4 && virtualKey <= VK_OEM_8) ||
		virtualKey == VK_OEM_102;
}

bool IsPrintable(wchar_t ch)
{
	return ch >= L' ' && ch != 0x7F;
}

bool IsKeyDown(UINT scanCode, HKL layout)
{
	const UINT virtualKey = MapVirtualKeyExW(scanCode, MAPVK_VSC_TO_VK, layout);
	return virtualKey != 0 && (GetAsyncKeyState(static_cast<int>(virtualKey)) & 0x8000) != 0;
}

}

wchar_t UsCharForScanCode(WORD scanCode)
{
	for (const UsKey& key : UsKeys)
	{
		if (key.ScanCode == scanCode)
			return key.Char;
	}
	return 0;
}

wchar_t CharForKey(UINT virtualKey, UINT scanCode, bool shift, HKL layout)
{
	BYTE keyboardState[256]{};
	if (shift)
		keyboardState[VK_SHIFT] = 0x80;

	// Bit 2: do not change the keyboard state (keeps pending dead keys intact, Windows 10 1607+).
	const UINT noStateChange = 0x4;
	wchar_t translated[8]{};
	const int count = ToUnicodeEx(virtualKey, scanCode, keyboardState, translated, ARRAYSIZE(translated), noStateChange, layout);
	return count > 0 && IsPrintable(translated[0]) ? translated[0] : 0;
}

bool IsSourceOf(const KEY_EVENT_RECORD& raw, wchar_t farChar)
{
	const wchar_t plain = UndoUsShift(farChar);
	if (IsAsciiLetter(plain) || IsDigit(plain))
		return raw.wVirtualKeyCode == static_cast<WORD>(plain >= L'a' && plain <= L'z' ? plain - L'a' + L'A' : plain);

	return IsOemKey(raw.wVirtualKeyCode) && UsCharForScanCode(raw.wVirtualScanCode) == plain;
}

wchar_t ResolveAltChar(wchar_t farChar, bool shift, const KEY_EVENT_RECORD* raw, HKL layout)
{
	if (raw && IsSourceOf(*raw, farChar))
	{
		if (IsPrintable(raw->uChar.UnicodeChar))
			return raw->uChar.UnicodeChar;

		const bool rawShift = (raw->dwControlKeyState & SHIFT_PRESSED) != 0;
		if (const wchar_t ch = CharForKey(raw->wVirtualKeyCode, raw->wVirtualScanCode, rawShift, layout))
			return ch;
	}

	const wchar_t plain = UndoUsShift(farChar);
	if (IsDigit(plain))
	{
		const wchar_t ch = CharForKey(plain, MapVirtualKeyExW(plain, MAPVK_VK_TO_VSC, layout), shift || plain != farChar, layout);
		return ch ? ch : farChar;
	}

	UINT scanCode = 0;
	for (const UsKey& key : UsKeys)
	{
		// Two keys have the same name; take the one that is held down, else the first.
		if (key.Char == plain && (scanCode == 0 || (!IsKeyDown(scanCode, layout) && IsKeyDown(key.ScanCode, layout))))
			scanCode = key.ScanCode;
	}

	const UINT virtualKey = scanCode ? MapVirtualKeyExW(scanCode, MAPVK_VSC_TO_VK, layout) : 0;
	if (!virtualKey)
		return farChar;

	// FAR sets Shift itself if the layout needs it to type the US character, so it means nothing then.
	const SHORT typedBy = VkKeyScanExW(plain, layout);
	const bool shiftIsFars = typedBy != -1 && (HIBYTE(typedBy) & 1) != 0;
	const wchar_t ch = CharForKey(virtualKey, scanCode, shift && !shiftIsFars, layout);
	return ch ? ch : farChar;
}

}
