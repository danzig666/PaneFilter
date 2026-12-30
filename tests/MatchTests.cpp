// Unit tests for src/Matching.cpp and src/KeyMap.cpp. Built with -DPANEFILTER_BUILD_TESTS=ON and run in CI.

#include <cstdio>
#include <string>

#include "KeyMap.hpp"
#include "Matching.hpp"

namespace {

int failures = 0;

void Expect(bool condition, const char* what)
{
	if (!condition)
	{
		std::printf("FAILED: %s\n", what);
		++failures;
	}
}

void ExpectFold(const std::wstring& text, const std::wstring& expected, const char* what)
{
	const std::wstring folded = match::FoldForMatch(text);
	if (folded != expected)
	{
		std::printf("FAILED: %s, got:", what);
		for (const wchar_t ch : folded)
			std::printf(" %04X", static_cast<unsigned>(ch));
		std::printf("\n");
		++failures;
	}
}

bool Matches(const std::wstring& name, const std::wstring& filter)
{
	return match::MatchesFolded(match::FoldForMatch(name), match::FoldForMatch(filter));
}

KEY_EVENT_RECORD RawKey(WORD virtualKey, WORD scanCode, wchar_t ch, DWORD state = LEFT_ALT_PRESSED)
{
	KEY_EVENT_RECORD key{};
	key.bKeyDown = TRUE;
	key.wVirtualKeyCode = virtualKey;
	key.wVirtualScanCode = scanCode;
	key.uChar.UnicodeChar = ch;
	key.dwControlKeyState = state;
	return key;
}

void ExpectChar(wchar_t actual, wchar_t expected, const char* what)
{
	if (actual != expected)
	{
		std::printf("FAILED: %s, got %04X\n", what, static_cast<unsigned>(actual));
		++failures;
	}
}

void TestAltKeys()
{
	const HKL hu = LoadKeyboardLayoutW(L"0000040E", KLF_NOTELLSHELL);
	const HKL us = LoadKeyboardLayoutW(L"00000409", KLF_NOTELLSHELL);
	Expect(hu && LOWORD(hu) == 0x040E, "Hungarian layout loads");
	Expect(us && LOWORD(us) == 0x0409, "US layout loads");

	// With the raw console event, which already has the character.
	KEY_EVENT_RECORD raw = RawKey(VK_OEM_1, 39, L'\u00E9');
	ExpectChar(keymap::ResolveAltChar(L';', false, &raw, hu), L'\u00E9', "Alt+e-acute, raw event");
	raw = RawKey(VK_OEM_102, 86, L'\u00ED');
	ExpectChar(keymap::ResolveAltChar(L'\\', false, &raw, hu), L'\u00ED', "Alt+i-acute, raw event");
	raw = RawKey(VK_OEM_5, 43, L'\u0171');
	ExpectChar(keymap::ResolveAltChar(L'\\', false, &raw, hu), L'\u0171', "Alt+u-double-acute, raw event");
	raw = RawKey(VK_OEM_1, 39, 0);
	ExpectChar(keymap::ResolveAltChar(L';', false, &raw, hu), L'\u00E9', "raw event without a character");
	raw = RawKey('M', 50, L'm');
	ExpectChar(keymap::ResolveAltChar(L'M', false, &raw, hu), L'm', "Alt+M, raw event");
	// An event of another key is not used.
	ExpectChar(keymap::ResolveAltChar(L';', false, &raw, hu), L'\u00E9', "stale raw event");

	// Without it. FAR adds Shift to Alt+' because a Hungarian keyboard types ' with Shift+1.
	ExpectChar(keymap::ResolveAltChar(L';', false, nullptr, hu), L'\u00E9', "Alt+e-acute");
	ExpectChar(keymap::ResolveAltChar(L'"', true, nullptr, hu), L'\u00E1', "Alt+a-acute");
	ExpectChar(keymap::ResolveAltChar(L'[', false, nullptr, hu), L'\u0151', "Alt+o-double-acute");
	ExpectChar(keymap::ResolveAltChar(L']', false, nullptr, hu), L'\u00FA', "Alt+u-acute");
	ExpectChar(keymap::ResolveAltChar(L'-', false, nullptr, hu), L'\u00FC', "Alt+u-umlaut");
	ExpectChar(keymap::ResolveAltChar(L'+', true, nullptr, hu), L'\u00F3', "Alt+o-acute");
	ExpectChar(keymap::ResolveAltChar(L'?', true, nullptr, hu), L'-', "Alt+minus on a Hungarian keyboard");
	ExpectChar(keymap::ResolveAltChar(L'\u00F6', false, nullptr, hu), L'\u00F6', "Alt+o-umlaut is passed through");
	ExpectChar(keymap::ResolveAltChar(L'A', false, nullptr, hu), L'A', "Alt+A");
	ExpectChar(keymap::ResolveAltChar(L'5', false, nullptr, hu), L'5', "Alt+5");
	ExpectChar(keymap::ResolveAltChar(L'-', false, nullptr, us), L'-', "Alt+minus on a US keyboard");
	ExpectChar(keymap::ResolveAltChar(L';', false, nullptr, us), L';', "Alt+; on a US keyboard");
	ExpectChar(keymap::ResolveAltChar(L'_', true, nullptr, us), L'_', "Alt+Shift+minus on a US keyboard");
}

}

int main()
{
	TestAltKeys();

	// Half of an emoji after an accented letter, as while typing it.
	Expect(Matches(L"\u00E9\xD83D\xDE00.txt", L"\u00E9\xD83D"), "accent and half a surrogate pair");
	Expect(Matches(L"\u00E9\xD83D\xDE00.txt", L"\u00E9\xD83D\xDE00"), "accent and emoji");

	// Folding.
	ExpectFold(L"\u00C1rv\u00EDzt\u0171r\u0151", L"arvizturo", "Arvizturo folds");
	ExpectFold(L"\u0141\u00F3d\u017A", L"lodz", "Lodz folds");
	ExpectFold(L"Cr\u00E8me Br\u00FBl\u00E9e", L"creme brulee", "Creme brulee folds");
	ExpectFold(L"\u00F8re", L"ore", "o with stroke folds");
	ExpectFold(L"Plain.TXT", L"plain.txt", "ASCII is lower-cased");
	ExpectFold(L"", L"", "empty string");

	// Unaccented filters find accented names.
	Expect(Matches(L"\u00E9let.txt", L"ele"), "e matches e-acute");
	Expect(Matches(L"k\u0151r.doc", L"kor"), "o matches o-double-acute");
	Expect(Matches(L"\u00C1RV\u00CDZ", L"arviz"), "case and accents ignored");
	Expect(Matches(L"\u0141\u00F3d\u017A.jpg", L"lodz"), "l matches l-stroke");

	// Accented filters still match.
	Expect(Matches(L"\u00E9let.txt", L"\u00E9l"), "e-acute matches e-acute");
	Expect(Matches(L"elet.txt", L"\u00E9l"), "e-acute matches e");

	// Wildcards.
	Expect(Matches(L"\u00C1rv\u00EDzt\u0171r\u0151.txt", L"*.txt"), "*.txt");
	Expect(Matches(L"\u00C1rv\u00EDzt\u0171r\u0151.txt", L"a?v"), "? matches one letter");
	Expect(!Matches(L"report.doc", L"*.txt"), "*.txt does not match .doc");
	Expect(Matches(L"report.doc", L"r*t.d"), "pattern in the middle");

	// Long names with many accents: NormalizeString's first size estimate is too small for these.
	const std::wstring longName =
		L"T4Terv Sáránd Önkormányzata településrendezési eszközök "
		L"módosítása településtervezési szerződésmódosítás 1. 2026.pdf";
	Expect(Matches(longName, L"sárá"), "long accented name, accented filter");
	Expect(Matches(longName, L"sara"), "long accented name, plain filter");
	Expect(Matches(L"T4Terv Sáránd településtervezési szerződés 2026 három terület.pdf", L"sárá"),
		"second long accented name");
	ExpectFold(L"áááááááááááááááááááá",
		L"aaaaaaaaaaaaaaaaaaaa", "all-accent name folds");

	// Plain substrings.
	Expect(Matches(L"report.doc", L"port"), "substring");
	Expect(!Matches(L"report.doc", L"x"), "missing letter");
	Expect(Matches(L"anything", L""), "empty filter matches everything");

	if (failures == 0)
		std::printf("All matching tests passed.\n");
	return failures == 0 ? 0 : 1;
}
