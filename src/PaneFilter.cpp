#include <windows.h>
#include <imm.h>
#include <strsafe.h>

#include <algorithm>
#include <cwctype>
#include <set>
#include <string>
#include <vector>

#include "plugin.hpp"
#include "FarApi.hpp"
#include "FarLang.h"
#include "Guids.hpp"
#include "KeyMap.hpp"
#include "Matching.hpp"
#include "Updater.hpp"
#include "version.hpp"

namespace
{
	struct SourceEntry
	{
		std::wstring Name;
		std::wstring MatchName;
		std::wstring FullPath;
		unsigned long long FileSize;
		FILETIME CreationTime;
		FILETIME LastAccessTime;
		FILETIME LastWriteTime;
		uintptr_t FileAttributes;
		bool IsDirectory;
	};

	struct PanelState
	{
		std::wstring SourceDirectory;
		std::wstring CurrentName;
		std::wstring FilterText;
		std::wstring PanelTitle;
		std::vector<SourceEntry> Entries;
		std::vector<size_t> FilteredIndices;
		bool ShowHidden;
		bool SkipRescan;
		// Set when the panel was filled with items it has not shown before; the recorded selection is
		// applied to them at the next redraw.
		bool SelectionPending;
		// Names selected in the real panel or in the filtered panel. Kept for items the filter hides
		// and restored in the real panel on exit.
		std::set<std::wstring> SelectedNames;
		OPENPANELINFO_SORTMODES SortMode;
		intptr_t SortOrder;
	};

	const wchar_t* const PanelColumnTitles[] = {nullptr, nullptr, nullptr};
	const PanelMode PanelModes[] =
	{
		{L"N,S,DM", L"0,10,17", PanelColumnTitles, L"N,S,DM", L"0,8,17", 0}
	};

	const wchar_t* GetMsg(int id)
	{
		return PsInfo.GetMsg(&MainGuid, id);
	}

	void ShowMessage(const std::vector<const wchar_t*>& lines)
	{
		PsInfo.Message(&MainGuid, &MessageGuid, FMSG_LEFTALIGN | FMSG_WARNING | FMSG_MB_OK, nullptr, lines.data(), lines.size(), 0);
	}

	bool IsPathSeparator(wchar_t ch)
	{
		return ch == L'\\' || ch == L'/';
	}

	std::wstring JoinPath(const std::wstring& directory, const std::wstring& name)
	{
		if (directory.empty())
			return name;

		if (IsPathSeparator(directory.back()))
			return directory + name;

		return directory + L'\\' + name;
	}

	bool IsAbsolutePath(const std::wstring& path)
	{
		return (path.size() > 1 && path[1] == L':') || (path.size() > 1 && IsPathSeparator(path[0]) && IsPathSeparator(path[1]));
	}

	std::wstring GetRootPath(const std::wstring& path)
	{
		if (path.size() > 1 && path[1] == L':')
			return path.substr(0, 2) + L'\\';

		if (path.size() > 2 && IsPathSeparator(path[0]) && IsPathSeparator(path[1]))
		{
			const size_t serverEnd = path.find_first_of(L"\\/", 2);
			if (serverEnd == std::wstring::npos)
				return path + L'\\';

			const size_t shareEnd = path.find_first_of(L"\\/", serverEnd + 1);
			return shareEnd == std::wstring::npos ? path + L'\\' : path.substr(0, shareEnd + 1);
		}

		return path;
	}

	std::wstring MakeLongPath(const std::wstring& path)
	{
		if (path.size() < MAX_PATH - 12 || path.compare(0, 4, L"\\\\?\\") == 0)
			return path;

		if (path.compare(0, 2, L"\\\\") == 0)
			return L"\\\\?\\UNC\\" + path.substr(2);

		return L"\\\\?\\" + path;
	}

	wchar_t NormalizeFilterChar(wchar_t ch)
	{
		return static_cast<wchar_t>(FSF.LLower(ch));
	}

	std::wstring TrimWhitespace(const std::wstring& text)
	{
		size_t start = 0;
		while (start < text.size() && iswspace(text[start]))
			++start;

		size_t end = text.size();
		while (end > start && iswspace(text[end - 1]))
			--end;

		return text.substr(start, end - start);
	}

	std::wstring NormalizeFilterText(const std::wstring& rawText)
	{
		std::wstring text = TrimWhitespace(rawText);
		for (wchar_t& ch : text)
			ch = NormalizeFilterChar(ch);
		return text;
	}

	bool StripPrefix(std::wstring& text, const wchar_t* prefix)
	{
		const size_t length = wcslen(prefix);
		if (text.size() <= length || text.compare(0, length, prefix) != 0)
			return false;

		text.erase(0, length);
		return true;
	}

	// The last key pressed in the console, before FAR translated it (see KeyMap.hpp).
	KEY_EVENT_RECORD LastConsoleKey{};

	HKL GetConsoleKeyboardLayout()
	{
		// The console window owns the input layout; FAR's own thread layout does not follow layout switches.
		// The thread of the window's IME window is the one that knows the layout, FAR asks it too.
		if (const HWND consoleWindow = GetConsoleWindow())
		{
			const HWND imeWindow = ImmGetDefaultIMEWnd(consoleWindow);
			if (const DWORD threadId = GetWindowThreadProcessId(imeWindow ? imeWindow : consoleWindow, nullptr))
			{
				if (const HKL layout = GetKeyboardLayout(threadId))
					return layout;
			}
		}

		return GetKeyboardLayout(0);
	}

	// Filter character for a key pressed with Alt, which FAR reports as farChar. Alt+- types '*'.
	wchar_t ResolveAltFilterChar(wchar_t farChar, bool shift, const KEY_EVENT_RECORD* raw)
	{
		const wchar_t ch = keymap::ResolveAltChar(farChar, shift, raw, GetConsoleKeyboardLayout());
		return ch == L'-' ? L'*' : ch;
	}

	// Parses FAR key names such as "AltA", "RAltShift;" or "CtrlAlt*" into a filter. The names are matched
	// with FAR's own capitalization, so that a typed filter such as "alto" is not taken for a key.
	bool TryExtractFilterFromKeyDescriptor(const std::wstring& rawText, std::wstring& filter)
	{
		static const wchar_t* const Modifiers[] = {L"LAlt", L"RAlt", L"Alt", L"LCtrl", L"RCtrl", L"Ctrl", L"Shift"};

		std::wstring text = TrimWhitespace(rawText);
		bool hasModifier = false;
		bool hasShift = false;
		for (bool stripped = true; stripped;)
		{
			stripped = false;
			for (const wchar_t* modifier : Modifiers)
			{
				if (StripPrefix(text, modifier))
				{
					hasShift = hasShift || modifier == Modifiers[ARRAYSIZE(Modifiers) - 1];
					stripped = hasModifier = true;
					break;
				}
			}
		}

		if (!hasModifier || text.empty())
			return false;

		// The only punctuation key FAR names with a word.
		if (text == L"BackSlash")
			text = L"\\";

		if (text.size() == 1)
		{
			// FAR writes the letters of key names in upper case.
			if (text[0] >= L'a' && text[0] <= L'z')
				return false;

			// The key that started the macro does not reach ProcessConsoleInputW, so there is no raw event.
			if (text[0] != L'*' && text[0] != L'?')
				text[0] = ResolveAltFilterChar(text[0], hasShift, nullptr);
		}
		else if (!match::ContainsWildcardChars(text))
			return false;

		filter = NormalizeFilterText(text);
		return !filter.empty();
	}

	std::wstring ParseStartupText(const std::wstring& rawText)
	{
		std::wstring filter;
		if (TryExtractFilterFromKeyDescriptor(rawText, filter))
			return filter;

		return NormalizeFilterText(rawText);
	}

	std::wstring CodePointToString(unsigned long long codePoint)
	{
		if (codePoint <= 0xFFFF)
			return std::wstring(1, static_cast<wchar_t>(codePoint));

		codePoint -= 0x10000;
		const wchar_t surrogates[] =
		{
			static_cast<wchar_t>(0xD800 + (codePoint >> 10)),
			static_cast<wchar_t>(0xDC00 + (codePoint & 0x3FF)),
		};
		return std::wstring(surrogates, ARRAYSIZE(surrogates));
	}

	bool HasPanels()
	{
		return PsInfo.PanelControl(PANEL_ACTIVE, FCTL_CHECKPANELSEXIST, 0, nullptr) != FALSE;
	}

	bool GetActivePanelInfo(PanelInfo& panelInfo)
	{
		panelInfo = {};
		panelInfo.StructSize = sizeof(panelInfo);
		return PsInfo.PanelControl(PANEL_ACTIVE, FCTL_GETPANELINFO, 0, &panelInfo) != FALSE;
	}

	bool GetPanelDirectory(HANDLE panel, std::wstring& directory)
	{
		const intptr_t requiredSize = PsInfo.PanelControl(panel, FCTL_GETPANELDIRECTORY, 0, nullptr);
		if (requiredSize <= 0)
			return false;

		std::vector<unsigned char> buffer(static_cast<size_t>(requiredSize));
		FarPanelDirectory* panelDirectory = reinterpret_cast<FarPanelDirectory*>(buffer.data());
		panelDirectory->StructSize = sizeof(FarPanelDirectory);

		if (!PsInfo.PanelControl(panel, FCTL_GETPANELDIRECTORY, requiredSize, panelDirectory))
			return false;

		directory = panelDirectory->Name ? panelDirectory->Name : L"";
		return true;
	}


	// command is FCTL_GETPANELITEM (index among all items) or FCTL_GETSELECTEDPANELITEM (index among
	// the selected ones). The buffer is reused between calls to avoid an allocation per item.
	bool GetPanelItemName(
		HANDLE panel, size_t index, std::wstring& fileName, bool* selected = nullptr, FILE_CONTROL_COMMANDS command = FCTL_GETPANELITEM)
	{
		const intptr_t requiredSize = PsInfo.PanelControl(panel, command, index, nullptr);
		if (requiredSize <= 0)
			return false;

		static std::vector<unsigned char> buffer;
		if (buffer.size() < static_cast<size_t>(requiredSize))
			buffer.resize(static_cast<size_t>(requiredSize));
		FarGetPluginPanelItem panelItemInfo{};
		panelItemInfo.StructSize = sizeof(panelItemInfo);
		panelItemInfo.Size = static_cast<size_t>(requiredSize);
		panelItemInfo.Item = reinterpret_cast<PluginPanelItem*>(buffer.data());

		if (!PsInfo.PanelControl(panel, command, index, &panelItemInfo))
			return false;

		if (!panelItemInfo.Item->FileName)
			return false;

		fileName = panelItemInfo.Item->FileName;
		if (selected)
			*selected = (panelItemInfo.Item->Flags & PPIF_SELECTED) != 0;
		return true;
	}

	// Records which of the items shown in the panel are selected. Items the panel does not show
	// keep their recorded state.
	void SyncSelectionFromPanel(PanelState& state, HANDLE panel)
	{
		PanelInfo panelInfo{};
		panelInfo.StructSize = sizeof(panelInfo);
		if (!PsInfo.PanelControl(panel, FCTL_GETPANELINFO, 0, &panelInfo))
			return;

		// Fast path for the plugin's own panel: it shows exactly the filtered entries, so asking FAR for
		// every item (two calls each, on every keystroke) is not needed. Clear the visible names and
		// add back only the selected items. With nothing selected FAR returns the current item, which
		// lacks PPIF_SELECTED and is skipped.
		if (panel != PANEL_ACTIVE && panelInfo.ItemsNumber == state.FilteredIndices.size())
		{
			if (!state.SelectedNames.empty())
			{
				for (const size_t entryIndex : state.FilteredIndices)
					state.SelectedNames.erase(state.Entries[entryIndex].Name);
			}

			for (size_t index = 0; index < panelInfo.SelectedItemsNumber; ++index)
			{
				std::wstring fileName;
				bool selected = false;
				if (GetPanelItemName(panel, index, fileName, &selected, FCTL_GETSELECTEDPANELITEM) && selected && fileName != L"..")
					state.SelectedNames.insert(fileName);
			}
			return;
		}

		for (size_t index = 0; index < panelInfo.ItemsNumber; ++index)
		{
			std::wstring fileName;
			bool selected = false;
			if (!GetPanelItemName(panel, index, fileName, &selected) || fileName == L"..")
				continue;

			if (selected)
				state.SelectedNames.insert(fileName);
			else
				state.SelectedNames.erase(fileName);
		}
	}

	// FAR ignores PPIF_SELECTED in the items a plugin returns and only carries selection over by name
	// for items the panel already showed. Items that (re)appear, at startup or when the filter gets
	// shorter, therefore have to be selected explicitly.
	void ApplySelectionToPanel(const PanelState& state, HANDLE panel)
	{
		if (state.SelectedNames.empty())
			return;

		PanelInfo panelInfo{};
		panelInfo.StructSize = sizeof(panelInfo);
		if (!PsInfo.PanelControl(panel, FCTL_GETPANELINFO, 0, &panelInfo))
			return;

		bool begun = false;
		for (size_t index = 0; index < panelInfo.ItemsNumber; ++index)
		{
			std::wstring fileName;
			bool selected = false;
			if (!GetPanelItemName(panel, index, fileName, &selected) || selected || state.SelectedNames.count(fileName) == 0)
				continue;

			if (!begun)
			{
				PsInfo.PanelControl(panel, FCTL_BEGINSELECTION, 0, nullptr);
				begun = true;
			}
			PsInfo.PanelControl(panel, FCTL_SETSELECTION, index, reinterpret_cast<void*>(static_cast<intptr_t>(TRUE)));
		}

		if (begun)
			PsInfo.PanelControl(panel, FCTL_ENDSELECTION, 0, nullptr);
	}

	void ApplyPendingSelection(PanelState& state, HANDLE panel)
	{
		if (!state.SelectionPending)
			return;

		state.SelectionPending = false;
		ApplySelectionToPanel(state, panel);
	}

	std::wstring EscapeLuaString(const std::wstring& text)
	{
		std::wstring escaped;
		escaped.reserve(text.size() + 8);
		for (const wchar_t ch : text)
		{
			switch (ch)
			{
			case L'\\':
				escaped += L"\\\\";
				break;
			case L'"':
				escaped += L"\\\"";
				break;
			case L'\r':
				escaped += L"\\r";
				break;
			case L'\n':
				escaped += L"\\n";
				break;
			case L'\t':
				escaped += L"\\t";
				break;
			default:
				escaped += ch;
				break;
			}
		}
		return escaped;
	}

	bool TryExtractFilterFromMacroValue(const FarMacroValue& value, std::wstring& filter)
	{
		switch (value.Type)
		{
		case FMVT_STRING:
			if (value.String && *value.String)
			{
				filter = ParseStartupText(value.String);
				return !filter.empty();
			}
			return false;

		case FMVT_INTEGER:
			if (value.Integer >= 1 && value.Integer <= 0x10FFFF)
			{
				filter = NormalizeFilterText(CodePointToString(static_cast<unsigned long long>(value.Integer)));
				return !filter.empty();
			}
			return false;

		case FMVT_DOUBLE:
			if (value.Double >= 1.0 && value.Double <= 0x10FFFF)
			{
				filter = NormalizeFilterText(CodePointToString(static_cast<unsigned long long>(value.Double)));
				return !filter.empty();
			}
			return false;

		default:
			return false;
		}
	}

	std::wstring GetStartupFilter(const OpenInfo* openInfo)
	{
		if (!openInfo)
			return L"";

		if ((openInfo->OpenFrom == OPEN_FROMMACRO || openInfo->OpenFrom == OPEN_LUAMACRO) && openInfo->Data)
		{
			const OpenMacroInfo* macroInfo = reinterpret_cast<const OpenMacroInfo*>(openInfo->Data);
			if (macroInfo->Values && macroInfo->Count)
			{
				for (size_t index = macroInfo->Count; index > 0; --index)
				{
					std::wstring filter;
					if (TryExtractFilterFromMacroValue(macroInfo->Values[index - 1], filter))
						return filter;
				}
			}
		}

		if (openInfo->OpenFrom == OPEN_COMMANDLINE && openInfo->Data)
		{
			const OpenCommandLineInfo* commandInfo = reinterpret_cast<const OpenCommandLineInfo*>(openInfo->Data);
			if (commandInfo->CommandLine)
				return ParseStartupText(commandInfo->CommandLine);
		}

		return L"";
	}

	void RebuildFiltered(PanelState& state)
	{
		const std::wstring foldedFilter = match::FoldForMatch(state.FilterText);
		state.FilteredIndices.clear();
		for (size_t index = 0; index < state.Entries.size(); ++index)
		{
			if (match::MatchesFolded(state.Entries[index].MatchName, foldedFilter))
				state.FilteredIndices.push_back(index);
		}
	}

	bool HasAnyMatchesForFilter(const PanelState& state, const std::wstring& filterText)
	{
		const std::wstring foldedFilter = match::FoldForMatch(filterText);
		for (const SourceEntry& entry : state.Entries)
		{
			if (match::MatchesFolded(entry.MatchName, foldedFilter))
				return true;
		}

		return false;
	}

	void UpdatePanelTitle(PanelState& state)
	{
		wchar_t buffer[512]{};
		StringCchPrintf(
			buffer,
			ARRAYSIZE(buffer),
			GetMsg(MPanelTitle),
			state.FilterText.c_str(),
			static_cast<unsigned>(state.FilteredIndices.size()),
			static_cast<unsigned>(state.Entries.size()));
		state.PanelTitle = buffer;
	}

	HANDLE FindFirst(const std::wstring& searchPattern, WIN32_FIND_DATAW& findData)
	{
		// FindExInfoBasic and FIND_FIRST_EX_LARGE_FETCH need Windows 7; older systems reject them.
		HANDLE findHandle = FindFirstFileExW(
			searchPattern.c_str(),
			FindExInfoBasic,
			&findData,
			FindExSearchNameMatch,
			nullptr,
			FIND_FIRST_EX_LARGE_FETCH);

		if (findHandle == INVALID_HANDLE_VALUE && GetLastError() == ERROR_INVALID_PARAMETER)
			findHandle = FindFirstFileW(searchPattern.c_str(), &findData);

		return findHandle;
	}

	bool EnumerateDirectory(PanelState& state, const std::wstring& directory)
	{
		state.Entries.clear();
		state.FilteredIndices.clear();
		state.SourceDirectory = directory;

		WIN32_FIND_DATAW findData{};
		const std::wstring searchPattern = MakeLongPath(JoinPath(directory, L"*"));
		HANDLE findHandle = FindFirst(searchPattern, findData);
		if (findHandle == INVALID_HANDLE_VALUE)
		{
			const DWORD error = GetLastError();
			UpdatePanelTitle(state);
			return error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_MORE_FILES;
		}

		do
		{
			const wchar_t* fileName = findData.cFileName;
			if (!fileName || fileName[0] == 0)
				continue;

			if (lstrcmpW(fileName, L".") == 0 || lstrcmpW(fileName, L"..") == 0)
				continue;

			if (!state.ShowHidden && (findData.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0)
				continue;

			SourceEntry entry{};
			entry.Name = fileName;
			entry.MatchName = match::FoldForMatch(entry.Name);
			entry.FullPath = JoinPath(directory, entry.Name);
			entry.FileSize = (static_cast<unsigned long long>(findData.nFileSizeHigh) << 32) | findData.nFileSizeLow;
			entry.CreationTime = findData.ftCreationTime;
			entry.LastAccessTime = findData.ftLastAccessTime;
			entry.LastWriteTime = findData.ftLastWriteTime;
			entry.FileAttributes = findData.dwFileAttributes;
			entry.IsDirectory = (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
			state.Entries.push_back(entry);
		}
		while (FindNextFileW(findHandle, &findData) != FALSE);

		FindClose(findHandle);

		RebuildFiltered(state);
		UpdatePanelTitle(state);
		return true;
	}

	bool CaptureInitialState(PanelState& state)
	{
		if (!HasPanels())
		{
			ShowMessage({GetMsg(MPluginTitle), GetMsg(MNoPanels), GetMsg(MInstructions)});
			return false;
		}

		PanelInfo panelInfo{};
		if (!GetActivePanelInfo(panelInfo) || panelInfo.PanelType != PTYPE_FILEPANEL || (panelInfo.Flags & PFLAGS_PLUGIN) != 0)
		{
			ShowMessage({GetMsg(MPluginTitle), GetMsg(MWrongPanelType), GetMsg(MInstructions)});
			return false;
		}

		if (!GetPanelDirectory(PANEL_ACTIVE, state.SourceDirectory))
		{
			ShowMessage({GetMsg(MPluginTitle), GetMsg(MWrongPanelType), GetMsg(MInstructions)});
			return false;
		}

		state.ShowHidden = (panelInfo.Flags & PFLAGS_SHOWHIDDEN) != 0;
		state.SortMode = panelInfo.SortMode;
		state.SortOrder = (panelInfo.Flags & PFLAGS_REVERSESORTORDER) != 0 ? 1 : 0;

		GetPanelItemName(PANEL_ACTIVE, panelInfo.CurrentItem, state.CurrentName);
		if (panelInfo.SelectedItemsNumber != 0)
			SyncSelectionFromPanel(state, PANEL_ACTIVE);

		if (!EnumerateDirectory(state, state.SourceDirectory))
		{
			ShowMessage({GetMsg(MPluginTitle), GetMsg(MCannotRead), state.SourceDirectory.c_str()});
			return false;
		}

		return true;
	}

	std::wstring GetCurrentVisibleName(HANDLE panel)
	{
		PanelInfo panelInfo{};
		panelInfo.StructSize = sizeof(panelInfo);
		if (!PsInfo.PanelControl(panel, FCTL_GETPANELINFO, 0, &panelInfo) || panelInfo.ItemsNumber == 0)
			return L"";

		std::wstring fileName;
		if (!GetPanelItemName(panel, panelInfo.CurrentItem, fileName))
			return L"";

		return fileName;
	}

	// Position of an item in the panel as FAR shows it, i.e. in the panel's sort order.
	size_t FindPanelIndexByName(HANDLE panel, const std::wstring& name)
	{
		PanelInfo panelInfo{};
		panelInfo.StructSize = sizeof(panelInfo);
		if (name.empty() || !PsInfo.PanelControl(panel, FCTL_GETPANELINFO, 0, &panelInfo))
			return 0;

		for (size_t index = 0; index < panelInfo.ItemsNumber; ++index)
		{
			std::wstring fileName;
			if (GetPanelItemName(panel, index, fileName) && fileName == name)
				return index;
		}

		return 0;
	}

	// Reloads the panel. The cursor goes to preferredName if given, otherwise to the first item
	// in the panel's sort order (for example the newest file when sorted by time).
	// mayShowNewItems is false when the filter only got longer: the panel then shows a subset of what it
	// showed before, FAR keeps the selection of those items itself, and nothing has to be re-applied.
	void RefreshPanel(PanelState& state, HANDLE panel, const std::wstring& preferredName, bool mayShowNewItems)
	{
		SyncSelectionFromPanel(state, panel);
		RebuildFiltered(state);
		UpdatePanelTitle(state);

		// The entries are already up to date, so the GetFindDataW call triggered here must not rescan the disk.
		state.SkipRescan = true;
		PsInfo.PanelControl(panel, FCTL_UPDATEPANEL, 1, nullptr);
		if (mayShowNewItems)
			ApplySelectionToPanel(state, panel);

		// FAR sorts the items itself, so the index has to be looked up in the updated panel.
		PanelRedrawInfo redrawInfo{};
		redrawInfo.StructSize = sizeof(redrawInfo);
		redrawInfo.CurrentItem = FindPanelIndexByName(panel, preferredName);
		redrawInfo.TopPanelItem = redrawInfo.CurrentItem > 5 ? redrawInfo.CurrentItem - 5 : 0;

		PsInfo.PanelControl(panel, FCTL_REDRAWPANEL, 0, &redrawInfo);
	}

	void CloseToDirectory(HANDLE panel, const std::wstring& directory)
	{
		PsInfo.PanelControl(panel, FCTL_CLOSEPANEL, 0, const_cast<wchar_t*>(directory.c_str()));
	}

	void CloseAndRunLuaMacro(HANDLE panel, const std::wstring& directory, const std::wstring& macroText)
	{
		CloseToDirectory(panel, directory);

		MacroSendMacroText macro{};
		macro.StructSize = sizeof(macro);
		macro.Flags = KMFLAGS_LUA;
		macro.SequenceText = macroText.c_str();
		PsInfo.MacroControl(&MainGuid, MCTL_SENDSTRING, MSSC_POST, &macro);
	}

	// FAR closes the plugin panel only after the current plugin call returns, so positioning the
	// cursor and restoring the selection in the real panel happen in a posted macro that runs afterwards.
	void CloseAndPositionOn(PanelState& state, HANDLE panel, const std::wstring& itemName, bool open)
	{
		SyncSelectionFromPanel(state, panel);

		const std::wstring& directory = state.SourceDirectory;
		std::wstring macroText = L"local found = false ";
		if (!itemName.empty())
			macroText += L"found = Panel.SetPath(0, \"" + EscapeLuaString(directory) + L"\", \"" + EscapeLuaString(itemName) + L"\") ";

		macroText += L"Panel.Select(0, 0, 0) ";
		if (!state.SelectedNames.empty())
		{
			// One call with the names separated by line breaks (mode 2) instead of one call per name.
			macroText += L"Panel.Select(0, 1, 2, \"";
			for (const std::wstring& name : state.SelectedNames)
				macroText += EscapeLuaString(name) + L"\\n";
			macroText += L"\") ";
		}

		if (open)
			macroText += L"if found then Keys(\"Enter\") end";

		CloseAndRunLuaMacro(panel, directory, macroText);
	}

	const SourceEntry* FindEntryByName(const PanelState& state, const std::wstring& fileName)
	{
		if (fileName.empty())
			return nullptr;

		for (const SourceEntry& entry : state.Entries)
		{
			if (entry.Name == fileName)
				return &entry;
		}

		return nullptr;
	}

	bool ExtractInputChar(const KEY_EVENT_RECORD& key, wchar_t& ch)
	{
		const bool ctrlPressed = (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
		const bool altPressed = (key.dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0;
		const bool shiftPressed = (key.dwControlKeyState & SHIFT_PRESSED) != 0;

		// Gray + and - are left to FAR, which selects and deselects groups of files with them.
		if (!altPressed && (key.wVirtualKeyCode == VK_ADD || key.wVirtualKeyCode == VK_SUBTRACT))
			return false;

		if (!ctrlPressed && key.wVirtualKeyCode == VK_MULTIPLY)
		{
			ch = L'*';
			return true;
		}

		if (ctrlPressed && !altPressed)
			return false;

		wchar_t typed = key.uChar.UnicodeChar;
		if (typed == 0)
			typed = keymap::CharForKey(key.wVirtualKeyCode, key.wVirtualScanCode, shiftPressed, GetConsoleKeyboardLayout());
		else if (altPressed)
			typed = ResolveAltFilterChar(typed, shiftPressed, &LastConsoleKey);

		if (typed < VK_SPACE || typed == 0x7F)
			return false;

		ch = typed;
		return true;
	}
}

extern "C" void WINAPI GetGlobalInfoW(GlobalInfo* globalInfo)
{
	globalInfo->StructSize = sizeof(*globalInfo);
	globalInfo->MinFarVersion = MAKEFARVERSION(3, 0, 0, 3192, VS_RELEASE);
	globalInfo->Version = MAKEFARVERSION(PLUGIN_VER_MAJOR, PLUGIN_VER_MINOR, PLUGIN_VER_PATCH, 0, VS_RELEASE);
	globalInfo->Guid = MainGuid;
	globalInfo->Title = L"PaneFilter";
	globalInfo->Description = L"In-pane live filter for the current directory";
	globalInfo->Author = L"D4nz1g";
}

extern "C" void WINAPI SetStartupInfoW(const PluginStartupInfo* startupInfo)
{
	PsInfo = *startupInfo;
	FSF = *startupInfo->FSF;
	PsInfo.FSF = &FSF;
	try
	{
		updater::CleanupOldFiles();  // leftovers of earlier updates that no FAR uses any more
	}
	catch (...)
	{
	}
}

extern "C" void WINAPI GetPluginInfoW(PluginInfo* pluginInfo)
{
	static const wchar_t* menuStrings[2];
	static const GUID menuGuids[] = {PluginMenuGuid, UpdateMenuGuid};
	menuStrings[0] = GetMsg(MPluginTitle);
	menuStrings[1] = GetMsg(MCheckForUpdates);

	pluginInfo->StructSize = sizeof(*pluginInfo);
	pluginInfo->PluginMenu.Strings = menuStrings;
	pluginInfo->PluginMenu.Count = ARRAYSIZE(menuStrings);
	pluginInfo->PluginMenu.Guids = menuGuids;
	pluginInfo->CommandPrefix = L"panefilter";
}

extern "C" HANDLE WINAPI OpenW(const OpenInfo* openInfo)
{
	if (openInfo && openInfo->OpenFrom == OPEN_PLUGINSMENU && openInfo->Guid && *openInfo->Guid == UpdateMenuGuid)
	{
		try
		{
			updater::CheckForUpdates();
		}
		catch (...)
		{
			fui::ShowError(L"Check for updates", L"The update check failed unexpectedly.");
		}
		return nullptr;
	}

	PanelState* state = new PanelState();
	state->FilterText = GetStartupFilter(openInfo);

	if (!CaptureInitialState(*state))
	{
		delete state;
		return nullptr;
	}

	if (state->FilteredIndices.empty())
	{
		if (state->FilterText.empty())
			ShowMessage({GetMsg(MPluginTitle), GetMsg(MNoEntries)});
		else
			MessageBeep(MB_OK);

		delete state;
		return nullptr;
	}

	// EnumerateDirectory has just filled the entries; the first GetFindDataW call can use them as is.
	state->SkipRescan = true;
	state->SelectionPending = !state->SelectedNames.empty();
	return state;
}

extern "C" intptr_t WINAPI GetFindDataW(GetFindDataInfo* findDataInfo)
{
	PanelState* state = static_cast<PanelState*>(findDataInfo->hPanel);
	if (!state)
		return FALSE;

	// FAR asks for fresh data after its own file operations (F5, F6, F8, ...), so rescan unless
	// the request came from a plain filter change.
	if (state->SkipRescan)
		state->SkipRescan = false;
	else if ((findDataInfo->OpMode & OPM_FIND) == 0)
		EnumerateDirectory(*state, state->SourceDirectory);

	findDataInfo->PanelItem = nullptr;
	findDataInfo->ItemsNumber = 0;
	if (state->FilteredIndices.empty())
		return TRUE;

	PluginPanelItem* items = static_cast<PluginPanelItem*>(calloc(state->FilteredIndices.size(), sizeof(PluginPanelItem)));
	if (!items)
		return FALSE;

	for (size_t visibleIndex = 0; visibleIndex < state->FilteredIndices.size(); ++visibleIndex)
	{
		const SourceEntry& entry = state->Entries[state->FilteredIndices[visibleIndex]];
		items[visibleIndex].FileName = entry.Name.c_str();
		items[visibleIndex].FileSize = entry.FileSize;
		// All times are needed: the panel inherits the real panel's sort mode, which may be by creation
		// or access time. FindFirstFile has no change time, so the write time stands in for it.
		items[visibleIndex].CreationTime = entry.CreationTime;
		items[visibleIndex].LastAccessTime = entry.LastAccessTime;
		items[visibleIndex].LastWriteTime = entry.LastWriteTime;
		items[visibleIndex].ChangeTime = entry.LastWriteTime;
		items[visibleIndex].FileAttributes = entry.FileAttributes;
	}

	findDataInfo->PanelItem = items;
	findDataInfo->ItemsNumber = state->FilteredIndices.size();
	return TRUE;
}

extern "C" void WINAPI FreeFindDataW(const FreeFindDataInfo* freeFindDataInfo)
{
	free(freeFindDataInfo->PanelItem);
}

extern "C" void WINAPI GetOpenPanelInfoW(OpenPanelInfo* openPanelInfo)
{
	PanelState* state = static_cast<PanelState*>(openPanelInfo->hPanel);
	openPanelInfo->StructSize = sizeof(*openPanelInfo);
	if (!state)
		return;

	openPanelInfo->Flags = OPIF_REALNAMES;
	openPanelInfo->CurDir = state->SourceDirectory.c_str();
	openPanelInfo->Format = L"PaneFilter";
	openPanelInfo->PanelTitle = state->PanelTitle.c_str();
	openPanelInfo->PanelModesArray = PanelModes;
	openPanelInfo->PanelModesNumber = ARRAYSIZE(PanelModes);
	openPanelInfo->StartPanelMode = 0;
	openPanelInfo->StartSortMode = state->SortMode;
	openPanelInfo->StartSortOrder = state->SortOrder;
	openPanelInfo->ShortcutData = state->SourceDirectory.c_str();
}

extern "C" intptr_t WINAPI ProcessPanelInputW(const ProcessPanelInputInfo* processInfo)
{
	PanelState* state = static_cast<PanelState*>(processInfo->hPanel);
	if (!state || processInfo->Rec.EventType != KEY_EVENT || !processInfo->Rec.Event.KeyEvent.bKeyDown)
		return FALSE;

	HANDLE panel = processInfo->hPanel;
	const KEY_EVENT_RECORD& key = processInfo->Rec.Event.KeyEvent;
	const bool ctrlPressed = (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
	const bool altPressed = (key.dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0;
	const bool shiftPressed = (key.dwControlKeyState & SHIFT_PRESSED) != 0;
	const bool noModifiers = !ctrlPressed && !altPressed && !shiftPressed;

	// A key can arrive before the first redraw; without this it would see the panel's items unselected.
	ApplyPendingSelection(*state, panel);

	if (noModifiers)
	{
		switch (key.wVirtualKeyCode)
		{
		case VK_ESCAPE:
			CloseAndPositionOn(*state, panel, state->CurrentName, false);
			return TRUE;

		case VK_BACK:
			if (!state->FilterText.empty())
			{
				// A character outside the BMP, such as an emoji, takes two elements.
				const wchar_t removed = state->FilterText.back();
				state->FilterText.pop_back();
				if (IS_LOW_SURROGATE(removed) && !state->FilterText.empty() && IS_HIGH_SURROGATE(state->FilterText.back()))
					state->FilterText.pop_back();
			}

			if (state->FilterText.empty())
				CloseAndPositionOn(*state, panel, state->CurrentName, false);
			else
				RefreshPanel(*state, panel, L"", true);
			return TRUE;

		case VK_DELETE:
			CloseAndPositionOn(
				*state,
				panel,
				state->FilterText.empty() ? state->CurrentName : GetCurrentVisibleName(panel),
				false);
			return TRUE;

		case VK_RETURN:
		{
			const SourceEntry* entry = FindEntryByName(*state, GetCurrentVisibleName(panel));
			if (!entry)
				return FALSE;

			if (entry->IsDirectory)
				CloseToDirectory(panel, entry->FullPath);
			else
				CloseAndPositionOn(*state, panel, entry->Name, true);
			return TRUE;
		}

		default:
			break;
		}
	}

	if (ctrlPressed && !altPressed && !shiftPressed && key.wVirtualKeyCode == 'R')
	{
		const std::wstring selectedName = GetCurrentVisibleName(panel);
		EnumerateDirectory(*state, state->SourceDirectory);
		RefreshPanel(*state, panel, selectedName, true);
		return TRUE;
	}

	wchar_t inputChar = 0;
	if (ExtractInputChar(key, inputChar))
	{
		const std::wstring candidateFilter = state->FilterText + NormalizeFilterChar(inputChar);
		if (HasAnyMatchesForFilter(*state, candidateFilter))
		{
			state->FilterText = candidateFilter;
			RefreshPanel(*state, panel, L"", false);
		}
		return TRUE;
	}

	return FALSE;
}

extern "C" intptr_t WINAPI ProcessPanelEventW(const ProcessPanelEventInfo* eventInfo)
{
	PanelState* state = static_cast<PanelState*>(eventInfo->hPanel);
	// The first redraw comes after FAR has loaded the items, so the selection taken over from the
	// real panel can be applied before anything is drawn.
	if (state && eventInfo->Event == FE_REDRAW)
		ApplyPendingSelection(*state, eventInfo->hPanel);

	return FALSE;
}

extern "C" intptr_t WINAPI ProcessConsoleInputW(ProcessConsoleInputInfo* inputInfo)
{
	// Only looks: ProcessPanelInputW gets punctuation keys pressed with Alt under their US names.
	if (inputInfo->Rec.EventType == KEY_EVENT && inputInfo->Rec.Event.KeyEvent.bKeyDown)
		LastConsoleKey = inputInfo->Rec.Event.KeyEvent;

	return 0;
}

extern "C" intptr_t WINAPI SetDirectoryW(const SetDirectoryInfo* setDirectoryInfo)
{
	PanelState* state = static_cast<PanelState*>(setDirectoryInfo->hPanel);
	if (!state || !setDirectoryInfo->Dir || setDirectoryInfo->Dir[0] == 0)
		return FALSE;

	// Find File and other silent traversals must not close the panel under FAR's feet.
	if ((setDirectoryInfo->OpMode & (OPM_FIND | OPM_SILENT)) != 0)
		return FALSE;

	std::wstring target = setDirectoryInfo->Dir;
	if (target == L"..")
	{
		CloseAndPositionOn(*state, setDirectoryInfo->hPanel, state->CurrentName, false);
		return TRUE;
	}

	if (IsPathSeparator(target[0]) && !IsAbsolutePath(target))
		target = GetRootPath(state->SourceDirectory) + target.substr(1);
	else if (!IsAbsolutePath(target))
		target = JoinPath(state->SourceDirectory, target);

	CloseToDirectory(setDirectoryInfo->hPanel, target);
	return TRUE;
}

extern "C" void WINAPI ClosePanelW(const ClosePanelInfo* closeInfo)
{
	delete static_cast<PanelState*>(closeInfo->hPanel);
}
