#include "Matching.hpp"

#include <windows.h>

#include <algorithm>


namespace match {

namespace {

bool IsCombiningMark(wchar_t ch)
{
	return (ch >= 0x0300 && ch <= 0x036F) || (ch >= 0x1AB0 && ch <= 0x1AFF) || (ch >= 0x1DC0 && ch <= 0x1DFF) ||
		(ch >= 0x20D0 && ch <= 0x20FF) || (ch >= 0xFE20 && ch <= 0xFE2F);
}

// Letters whose accent is part of the letter itself, so Unicode decomposition leaves them alone.
wchar_t FoldStandaloneLetter(wchar_t ch)
{
	switch (ch)
	{
	case 0x0142: return L'l';  // ł
	case 0x0140: return L'l';  // ŀ
	case 0x00F8: return L'o';  // ø
	case 0x0111: return L'd';  // đ
	case 0x00F0: return L'd';  // ð
	case 0x0127: return L'h';  // ħ
	case 0x0167: return L't';  // ŧ
	case 0x0131: return L'i';  // ı
	default: return ch;
	}
}

bool WildcardMatch(const wchar_t* text, const wchar_t* pattern)
{
	const wchar_t* star = nullptr;
	const wchar_t* retryText = nullptr;

	while (*text)
	{
		if (*pattern == L'*')
		{
			star = pattern++;
			retryText = text;
			continue;
		}

		if (*pattern == L'?' || *pattern == *text)
		{
			++pattern;
			++text;
			continue;
		}

		if (star)
		{
			pattern = star + 1;
			text = ++retryText;
			continue;
		}

		return false;
	}

	while (*pattern == L'*')
		++pattern;

	return *pattern == 0;
}

std::wstring BuildWildcardPattern(const std::wstring& filter)
{
	std::wstring pattern = filter;
	if (pattern.front() != L'*')
		pattern.insert(pattern.begin(), L'*');
	if (pattern.back() != L'*')
		pattern.push_back(L'*');
	return pattern;
}

}

namespace {

// NormalizeString rejects the whole text if it contains half of a surrogate pair: a file name may, and
// the filter does while an emoji is being typed. Decomposes such text one character at a time.
std::wstring DecomposeEachChar(const std::wstring& text)
{
	std::wstring result;
	for (const wchar_t ch : text)
	{
		wchar_t buffer[32];
		const int size = (ch >= 0xD800 && ch <= 0xDFFF) ? 0 :
			 NormalizeString(NormalizationD, &ch, 1, buffer, ARRAYSIZE(buffer));
		if (size > 0)
			result.append(buffer, static_cast<size_t>(size));
		else
			result.push_back(ch);
	}
	return result;
}

}

std::wstring FoldForMatch(const std::wstring& text)
{
	if (text.empty())
		return text;

	std::wstring lower = text;
	CharLowerBuffW(&lower[0], static_cast<DWORD>(lower.size()));

	// Canonical decomposition (NFD) splits accented letters into the base letter plus combining marks.
	// The size NormalizeString returns for a null buffer is only an estimate and is often too small
	// for names with many accented letters (e.g. 130 for a name that needs 150). The call then fails
	// with ERROR_INSUFFICIENT_BUFFER and returns the negated new estimate, so grow and retry.
	std::wstring decomposed = lower;
	int capacity = NormalizeString(NormalizationD, lower.c_str(), static_cast<int>(lower.size()), nullptr, 0);
	if (capacity <= 0)
		decomposed = DecomposeEachChar(lower);
	for (int attempt = 0; capacity > 0 && attempt < 10; ++attempt)
	{
		std::wstring buffer(static_cast<size_t>(capacity), L'\0');
		const int size = NormalizeString(NormalizationD, lower.c_str(), static_cast<int>(lower.size()), &buffer[0], capacity);
		if (size > 0)
		{
			buffer.resize(static_cast<size_t>(size));
			decomposed = std::move(buffer);
			break;
		}

		if (GetLastError() != ERROR_INSUFFICIENT_BUFFER)
		{
			decomposed = DecomposeEachChar(lower);
			break;
		}

		// -size is the new estimate; make sure the buffer grows even if it is not larger.
		capacity = (std::max)(-size, capacity * 2);
	}

	std::wstring folded;
	folded.reserve(decomposed.size());
	for (const wchar_t ch : decomposed)
	{
		if (!IsCombiningMark(ch))
			folded.push_back(FoldStandaloneLetter(ch));
	}

	return folded;
}

bool ContainsWildcardChars(const std::wstring& filter)
{
	return filter.find(L'*') != std::wstring::npos || filter.find(L'?') != std::wstring::npos;
}

bool MatchesFolded(const std::wstring& foldedName, const std::wstring& foldedFilter)
{
	if (foldedFilter.empty())
		return true;

	if (ContainsWildcardChars(foldedFilter))
		return WildcardMatch(foldedName.c_str(), BuildWildcardPattern(foldedFilter).c_str());

	return foldedName.find(foldedFilter) != std::wstring::npos;
}

}
