// UT4 Voice Client GUI Installer
// Installs the one-time voice account enrollment helper for the current user.
// This installer never asks for or handles the user's UT4 password.
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <sddl.h>
#include <userenv.h>
#include <tlhelp32.h>
#include <algorithm>
#include <string>
#include <vector>
#include <fstream>
#include <cwctype>
#include "client_update.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "userenv.lib")

namespace {

constexpr int kAcceptCheck = 1002;
constexpr int kInstallButton = 1003;
constexpr int kCancelButton = 1004;
constexpr int kStatusLabel = 1006;
constexpr int kDisclaimerBox = 1007;
constexpr int kIconStatic = 1008;
constexpr UINT_PTR kLoginPollTimer = 1;

HWND g_accept_check = nullptr;
HWND g_install_button = nullptr;
HWND g_cancel_button = nullptr;
HWND g_status_label = nullptr;
HWND g_disclaimer_box = nullptr;
HFONT g_font = nullptr;
HFONT g_title_font = nullptr;
HICON g_ut4_icon = nullptr;
HANDLE g_interactive_user_token = nullptr;
HANDLE g_login_process = nullptr;
FILETIME g_login_started_at{};
std::wstring g_user_local_app_data;
std::wstring g_install_dir;
std::wstring g_login_path;
std::wstring g_game_root;
std::wstring g_game_path;

std::wstring module_directory() {
	wchar_t path[MAX_PATH]{};
	DWORD length = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
	if (length == 0 || length >= ARRAYSIZE(path)) return L".";
	std::wstring result(path, length);
	size_t slash = result.find_last_of(L"\\/");
	return slash == std::wstring::npos ? L"." : result.substr(0, slash);
}

std::wstring known_folder(REFKNOWNFOLDERID folder_id, HANDLE token, DWORD flags = 0) {
	PWSTR path = nullptr;
	if (FAILED(SHGetKnownFolderPath(folder_id, flags, token, &path))) return {};
	std::wstring result(path);
	CoTaskMemFree(path);
	return result;
}

std::vector<std::wstring> desktop_directories() {
	std::vector<std::wstring> directories;
	auto add_directory = [&directories](const std::wstring& directory) {
		if (directory.empty()) return;
		for (const auto& existing : directories) {
			if (_wcsicmp(existing.c_str(), directory.c_str()) == 0) return;
		}
		directories.push_back(directory);
	};
	add_directory(known_folder(FOLDERID_Desktop, g_interactive_user_token));
	add_directory(known_folder(FOLDERID_Desktop, g_interactive_user_token, KF_FLAG_DEFAULT));
	const std::wstring profile = known_folder(FOLDERID_Profile, g_interactive_user_token);
	if (!profile.empty()) {
		add_directory(profile + L"\\Desktop");
		add_directory(profile + L"\\OneDrive\\Desktop");
	}
	return directories;
}

void notify_desktop_changed(const std::wstring& directory) {
	SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSH, directory.c_str(), nullptr);
}

bool initialize_interactive_user(std::wstring& error) {
	HWND shell = GetShellWindow();
	if (!shell) {
		error = L"Windows could not identify the signed-in desktop user.";
		return false;
	}
	DWORD process_id = 0;
	GetWindowThreadProcessId(shell, &process_id);
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
	if (!process) {
		error = L"Windows could not open the signed-in user's desktop process.";
		return false;
	}
	HANDLE token = nullptr;
	bool opened = OpenProcessToken(process, TOKEN_QUERY | TOKEN_DUPLICATE, &token) != FALSE;
	CloseHandle(process);
	if (!opened) {
		error = L"Windows could not read the signed-in user's security token.";
		return false;
	}
	DWORD access = TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY |
		TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID;
	bool duplicated = DuplicateTokenEx(token, access, nullptr, SecurityImpersonation,
		TokenPrimary, &g_interactive_user_token) != FALSE;
	CloseHandle(token);
	if (!duplicated) {
		error = L"Windows could not create a launch token for the signed-in user.";
		return false;
	}
	g_user_local_app_data = known_folder(FOLDERID_LocalAppData, g_interactive_user_token);
	if (g_user_local_app_data.empty()) {
		CloseHandle(g_interactive_user_token);
		g_interactive_user_token = nullptr;
		error = L"Windows could not locate the signed-in user's LocalAppData folder.";
		return false;
	}
	return true;
}

bool is_new_nonempty_file(const std::wstring& path) {
	WIN32_FILE_ATTRIBUTE_DATA attributes{};
	if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes) ||
		CompareFileTime(&attributes.ftLastWriteTime, &g_login_started_at) < 0) {
		return false;
	}
	ULARGE_INTEGER size{};
	size.HighPart = attributes.nFileSizeHigh;
	size.LowPart = attributes.nFileSizeLow;
	return size.QuadPart > 0 && size.QuadPart <= 1024 * 1024;
}

bool account_credentials_verified() {
	const std::wstring ticket = g_user_local_app_data + L"\\UT4VoiceRelay\\relay-ticket.bin";
	return is_new_nonempty_file(ticket) && is_new_nonempty_file(ticket + L".transport-key");
}

bool ensure_directory(const std::wstring& path) {
	if (CreateDirectoryW(path.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) return true;
	return false;
}

bool copy_file(const std::wstring& source, const std::wstring& destination) {
	return CopyFileW(source.c_str(), destination.c_str(), FALSE) != FALSE;
}

bool delete_file_if_present(const std::wstring& path) {
	if (DeleteFileW(path.c_str())) return true;
	return GetLastError() == ERROR_FILE_NOT_FOUND;
}

std::wstring factory_backup_root() {
	const std::wstring program_data = known_folder(FOLDERID_ProgramData, nullptr);
	return program_data.empty() ? std::wstring() : program_data + L"\\UT4VoiceClient\\FactoryBackup";
}

std::wstring factory_backup_directory(const std::wstring& game_root) {
	const std::wstring root = factory_backup_root();
	if (root.empty()) return {};
	std::wstring normalized = game_root;
	while (!normalized.empty() && (normalized.back() == L'\\' || normalized.back() == L'/')) normalized.pop_back();
	for (wchar_t& character : normalized) character = static_cast<wchar_t>(towlower(character));
	BYTE hash[32]{};
	DWORD hash_size = sizeof(hash);
	if (!CryptHashCertificate2(BCRYPT_SHA256_ALGORITHM, 0, nullptr,
		reinterpret_cast<const BYTE*>(normalized.data()), static_cast<DWORD>(normalized.size() * sizeof(wchar_t)),
		hash, &hash_size)) return {};
	const std::string key = client_update::hex(hash, hash_size);
	return root + L"\\" + std::wstring(key.begin(), key.end());
}

bool file_exists(const std::wstring& path) {
	return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool write_game_root(const std::wstring& root, std::wstring& error) {
	const std::wstring path = g_user_local_app_data + L"\\UT4VoiceClient\\game-root.bin";
	HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		error = L"Could not save the selected UT4 installation path for the uninstaller.";
		return false;
	}
	DWORD written = 0;
	const DWORD bytes = static_cast<DWORD>(root.size() * sizeof(wchar_t));
	const bool saved = WriteFile(file, root.data(), bytes, &written, nullptr) && written == bytes;
	CloseHandle(file);
	if (!saved) error = L"Could not save the selected UT4 installation path for the uninstaller.";
	return saved;
}

bool read_game_root(std::wstring& root) {
	const std::wstring path = g_user_local_app_data + L"\\UT4VoiceClient\\game-root.bin";
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return false;
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 32768 ||
		(size.QuadPart % sizeof(wchar_t)) != 0) {
		CloseHandle(file);
		return false;
	}
	std::vector<wchar_t> buffer(static_cast<size_t>(size.QuadPart / sizeof(wchar_t)));
	DWORD read = 0;
	const bool loaded = ReadFile(file, buffer.data(), static_cast<DWORD>(size.QuadPart), &read, nullptr) &&
		read == static_cast<DWORD>(size.QuadPart);
	CloseHandle(file);
	if (!loaded || std::find(buffer.begin(), buffer.end(), L'\0') != buffer.end()) return false;
	root.assign(buffer.begin(), buffer.end());
	return !root.empty();
}

bool files_equal(const std::wstring& left, const std::wstring& right) {
	std::vector<BYTE> first, second;
	return client_update::read_file(left, first) && client_update::read_file(right, second) && first == second;
}

bool create_marker(const std::wstring& path) {
	HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
	if (file == INVALID_HANDLE_VALUE) return false;
	CloseHandle(file);
	return true;
}

bool client_installation_recorded() {
	return file_exists(g_user_local_app_data + L"\\UT4VoiceClient\\client-release.json");
}

bool migrate_legacy_factory_state(const std::wstring& name, const std::wstring& recovery) {
	if (file_exists(recovery) || file_exists(recovery + L".absent")) return true;
	const std::wstring legacy = factory_backup_root() + L"\\" + name;
	if (file_exists(legacy)) return CopyFileW(legacy.c_str(), recovery.c_str(), TRUE) != FALSE;
	if (file_exists(legacy + L".absent")) return create_marker(recovery + L".absent");
	return true;
}

bool save_original_state(const std::wstring& live, const std::wstring& backup,
	const std::wstring& recovery, const std::wstring& replacement, std::wstring& error) {
	const std::wstring backup_absent = backup + L".absent";
	const std::wstring recovery_absent = recovery + L".absent";
	const bool live_exists = file_exists(live);
	const bool live_is_replacement = live_exists && files_equal(live, replacement);
	const bool recovery_exists = file_exists(recovery);
	const bool recovery_marks_absent = file_exists(recovery_absent);
	const bool durable_matches_live = live_exists ? (recovery_exists && files_equal(live, recovery)) : recovery_marks_absent;

	// No installed-client record plus a different game state means UT4 was repaired or reinstalled.
	// Refresh the durable baseline from that clean state, including the valid "file absent" case.
	if (!client_installation_recorded() && !live_is_replacement && !durable_matches_live) {
		if (!delete_file_if_present(recovery) || !delete_file_if_present(recovery_absent) ||
			!delete_file_if_present(backup) || !delete_file_if_present(backup_absent)) {
			error = L"Could not clear obsolete factory backup state.";
			return false;
		}
		if (live_exists) {
			if (!CopyFileW(live.c_str(), recovery.c_str(), FALSE) || !CopyFileW(live.c_str(), backup.c_str(), FALSE)) {
				error = L"Could not save the reinstalled game's original DLL.";
				return false;
			}
		} else if (!create_marker(recovery_absent) || !create_marker(backup_absent)) {
			error = L"Could not record that the original game DLL was absent.";
			return false;
		}
		return true;
	}

	if (recovery_exists && !files_equal(recovery, replacement)) {
		if ((!file_exists(backup) || !files_equal(backup, recovery)) && !CopyFileW(recovery.c_str(), backup.c_str(), FALSE)) {
			error = L"Could not restore the adjacent .original backup from durable recovery storage.";
			return false;
		}
		if (!delete_file_if_present(backup_absent) || !delete_file_if_present(recovery_absent)) {
			error = L"Could not repair factory backup state markers.";
			return false;
		}
		return files_equal(backup, recovery);
	}
	if (recovery_marks_absent) {
		if (!delete_file_if_present(backup) || !create_marker(backup_absent)) {
			error = L"Could not restore the original absent-file state.";
			return false;
		}
		return true;
	}
	if (file_exists(backup) && !files_equal(backup, replacement)) {
		if (!CopyFileW(backup.c_str(), recovery.c_str(), FALSE) ||
			!delete_file_if_present(backup_absent) || !delete_file_if_present(recovery_absent)) {
			error = L"Could not rebuild durable recovery storage from the .original backup.";
			return false;
		}
		return true;
	}
	if (file_exists(backup_absent)) {
		if (!delete_file_if_present(recovery) || !create_marker(recovery_absent)) {
			error = L"Could not rebuild the durable absent-file state.";
			return false;
		}
		return true;
	}
	const size_t slash = live.find_last_of(L"\\/");
	const std::wstring name = slash == std::wstring::npos ? live : live.substr(slash + 1);
	if (client_installation_recorded() && live_is_replacement && !recovery_exists && !recovery_marks_absent &&
		!file_exists(backup) && !file_exists(backup_absent) && _wcsicmp(name.c_str(), L"version.dll") == 0) {
		if (!create_marker(recovery_absent) || !create_marker(backup_absent)) {
			error = L"Could not migrate the legacy originally-absent version.dll state.";
			return false;
		}
		return true;
	}
	error = L"No trustworthy original state is available. Repair or reinstall UT4, then run the Voice Client installer again.";
	return false;
}

bool initialize_relay_config(const std::wstring& helper, std::wstring& error) {
	LPVOID environment = nullptr;
	if (!CreateEnvironmentBlock(&environment, g_interactive_user_token, FALSE)) {
		error = L"Windows could not create the signed-in user's configuration environment.";
		return false;
	}
	std::wstring command = L"\"" + helper + L"\" --init-config";
	std::vector<wchar_t> mutable_command(command.begin(), command.end());
	mutable_command.push_back(L'\0');
	STARTUPINFOW startup{sizeof(startup)};
	PROCESS_INFORMATION process{};
	const BOOL launched = CreateProcessWithTokenW(g_interactive_user_token, LOGON_WITH_PROFILE,
		helper.c_str(), mutable_command.data(), CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
		environment, module_directory().c_str(), &startup, &process);
	DestroyEnvironmentBlock(environment);
	if (!launched) {
		error = L"Windows could not start voice configuration as the signed-in user.";
		return false;
	}
	CloseHandle(process.hThread);
	DWORD code = 1;
	const bool succeeded = WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
		GetExitCodeProcess(process.hProcess, &code) && code == 0;
	CloseHandle(process.hProcess);
	if (!succeeded) error = L"Voice configuration could not be created or is invalid. Check the existing connection.ini and any legacy relay environment settings.";
	return succeeded;
}

void set_status(const wchar_t* text) {
	SetWindowTextW(g_status_label, text);
}

void show_error(HWND owner, const wchar_t* text) {
	MessageBoxW(owner, text, L"UT4 Community Convergence Launcher Installer", MB_OK | MB_ICONERROR);
}

void show_info(HWND owner, const wchar_t* text) {
	MessageBoxW(owner, text, L"UT4 Community Convergence Launcher Installer", MB_OK | MB_ICONINFORMATION);
}

bool is_directory(const std::wstring& path) {
	DWORD attributes = GetFileAttributesW(path.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::vector<std::wstring> default_ut4_roots() {
	std::vector<std::wstring> roots;
	std::vector<std::wstring> seen;
	auto add_root = [&roots, &seen](const std::wstring& candidate) {
		if (candidate.empty()) return;
		for (const auto& existing : seen) {
			if (_wcsicmp(existing.c_str(), candidate.c_str()) == 0) return;
		}
		seen.push_back(candidate);
		roots.push_back(candidate);
	};

	wchar_t program_files[MAX_PATH]{};
	if (SHGetFolderPathW(nullptr, CSIDL_PROGRAM_FILES, nullptr, SHGFP_TYPE_CURRENT, program_files) == S_OK) {
		add_root(std::wstring(program_files) + L"\\UnrealTournament");
	}
	if (SHGetFolderPathW(nullptr, CSIDL_PROGRAM_FILESX86, nullptr, SHGFP_TYPE_CURRENT, program_files) == S_OK) {
		add_root(std::wstring(program_files) + L"\\UnrealTournament");
	}
	add_root(L"C:\\Program Files\\UnrealTournament");
	add_root(L"C:\\Program Files (x86)\\UnrealTournament");
	return roots;
}

bool is_valid_ut4_root(const std::wstring& root) {
	return is_directory(root + L"\\Engine") && is_directory(root + L"\\UnrealTournament");
}

HICON find_ut4_icon() {
	std::vector<std::wstring> candidates;
	wchar_t program_files[MAX_PATH]{};
	if (SHGetFolderPathW(nullptr, CSIDL_PROGRAM_FILES, nullptr, SHGFP_TYPE_CURRENT, program_files) == S_OK) {
		candidates.emplace_back(std::wstring(program_files) + L"\\UnrealTournament\\Engine\\Binaries\\Win64\\UE4-Win64-Shipping.exe");
	}
	wchar_t local_app_data_path[MAX_PATH]{};
	if (SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local_app_data_path) == S_OK) {
		candidates.emplace_back(std::wstring(local_app_data_path) + L"\\UnrealTournament\\Saved\\Config\\WindowsNoEditor\\Engine.ini");
	}
	for (const std::wstring& candidate : candidates) {
		if (candidate.size() > 5 && candidate.compare(candidate.size() - 4, 4, L".exe") == 0) {
			HICON large_icon = nullptr;
			HICON small_icon = nullptr;
			if (ExtractIconExW(candidate.c_str(), 0, &large_icon, &small_icon, 1) > 0) {
				if (small_icon) DestroyIcon(small_icon);
				if (large_icon) return large_icon;
			}
		}
	}
	return LoadIcon(nullptr, IDI_APPLICATION);
}

bool create_shortcut(const std::wstring& shortcut_path, const std::wstring& target,
	const std::wstring& arguments, const std::wstring& description, const std::wstring& icon,
	int show_command = SW_SHOWNORMAL, const std::wstring& working_directory = L"") {
	IShellLinkW* link = nullptr;
	IPersistFile* persist = nullptr;
	HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
		IID_IShellLinkW, reinterpret_cast<void**>(&link));
	if (SUCCEEDED(hr)) hr = link->SetPath(target.c_str());
	if (SUCCEEDED(hr) && !arguments.empty()) hr = link->SetArguments(arguments.c_str());
	if (SUCCEEDED(hr) && !working_directory.empty()) hr = link->SetWorkingDirectory(working_directory.c_str());
	if (SUCCEEDED(hr)) hr = link->SetDescription(description.c_str());
	if (SUCCEEDED(hr)) hr = link->SetIconLocation(icon.c_str(), 0);
	if (SUCCEEDED(hr)) hr = link->SetShowCmd(show_command);
	if (SUCCEEDED(hr)) hr = link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&persist));
	if (SUCCEEDED(hr)) hr = persist->Save(shortcut_path.c_str(), TRUE);
	if (persist) persist->Release();
	if (link) link->Release();
	return SUCCEEDED(hr);
}

bool remove_legacy_client_shortcuts(const std::vector<std::wstring>& desktops, std::wstring& error) {
	bool cleaned = true;
	for (const auto& desktop : desktops) {
		const DWORD attributes = GetFileAttributesW(desktop.c_str());
		if (attributes == INVALID_FILE_ATTRIBUTES) {
			const DWORD code = GetLastError();
			if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) continue;
			if (cleaned) error = L"Could not inspect desktop folder: " + desktop;
			cleaned = false;
			continue;
		}
		for (const wchar_t* name : {L"UT4 Voice Host.lnk", L"Unreal Tournament 4 with Voice.lnk",
			L"UT4 Voice Client.lnk", L"UT4 Voice Account Setup.lnk", L"UT4 Friends.lnk", L"UT4 Voice Friends.lnk", L"UT4 Voice Client Uninstaller.lnk"}) {
			const std::wstring path = desktop + L"\\" + name;
			if (!delete_file_if_present(path)) {
				if (cleaned) error = L"Could not remove the old desktop shortcut: " + path;
				cleaned = false;
			}
		}
	}
	return cleaned;
}

bool create_client_shortcuts(const std::wstring& root, std::wstring& error) {
	g_install_dir = g_user_local_app_data + L"\\UT4VoiceClient";
	g_login_path = g_install_dir + L"\\voice_login.exe";
	g_game_path = root + L"\\Engine\\Binaries\\Win64\\UE4-Win64-Shipping.exe";
	const std::wstring uninstaller = g_install_dir + L"\\UT4VoiceClient-Uninstaller.exe";
	if (!file_exists(g_login_path) || !file_exists(g_game_path) || !file_exists(uninstaller)) {
		error = L"The installed Voice Client files are incomplete, so its desktop shortcuts could not be created.";
		return false;
	}
	if (!write_game_root(root, error)) return false;
	const std::vector<std::wstring> desktops = desktop_directories();
	if (desktops.empty()) {
		error = L"Windows could not locate the signed-in user's desktop to create Voice Client shortcuts.";
		return false;
	}
	const std::wstring& desktop = desktops.front();
	const std::wstring powershell = known_folder(FOLDERID_System, nullptr) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
	const bool created = create_shortcut(desktop + L"\\UT4 Convergence Account Setup.lnk", g_login_path, L"",
		L"Change the UT4 account used for automatic voice chat authentication", g_login_path) &&
		create_shortcut(desktop + L"\\UT4 Community Convergence Launcher.lnk", g_login_path,
			L"--launch-game \"" + g_game_path + L"\"", L"Start UT4 with Convergence", g_game_path, SW_HIDE) &&
		create_shortcut(desktop + L"\\UT4 Convergence Friends.lnk", powershell,
			L"-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + g_install_dir + L"\\Start-UT4Voice.ps1\" -ShowFriends",
			L"Show master server friends", g_login_path, SW_HIDE) &&
		create_shortcut(desktop + L"\\UT4 Convergence Uninstaller.lnk", uninstaller, L"",
			L"Remove UT4 Community Convergence Launcher", uninstaller);
	if (!created) {
		for (const auto& changed_desktop : desktops) notify_desktop_changed(changed_desktop);
		error = L"Windows could not create one or more Convergence desktop shortcuts; old shortcuts were preserved.";
		return false;
	}
	const bool cleaned = remove_legacy_client_shortcuts(desktops, error);
	for (const auto& changed_desktop : desktops) notify_desktop_changed(changed_desktop);
	return cleaned;
}

bool write_voice_ini_patch_script(const std::wstring& path) {
	static const char script[] =
		"$ErrorActionPreference = 'Stop'\r\n"
		"$ini = Join-Path $env:USERPROFILE 'Documents\\UnrealTournament\\Saved\\Config\\WindowsNoEditor\\Engine.ini'\r\n"
		"if (-not (Test-Path -LiteralPath $ini)) { exit 0 }\r\n"
		"$content = [IO.File]::ReadAllText($ini)\r\n"
		"$onlinePattern = '(?ms)(^\\[OnlineSubsystem\\]\\r?\\n(?:(?!^\\[).)*?^bHasVoiceEnabled\\s*=)[^\\r\\n]*'\r\n"
		"$voicePattern = '(?ms)(^\\[Voice\\]\\r?\\n(?:(?!^\\[).)*?^bEnabled\\s*=)[^\\r\\n]*'\r\n"
		"if ([regex]::IsMatch($content, $onlinePattern)) { $content = [regex]::Replace($content, $onlinePattern, '${1}false', 1) } else { $content += \"`r`n[OnlineSubsystem]`r`nbHasVoiceEnabled=false`r`n\" }\r\n"
		"if ([regex]::IsMatch($content, $voicePattern)) { $content = [regex]::Replace($content, $voicePattern, '${1}false', 1) } else { $content += \"`r`n[Voice]`r`nbEnabled=false`r`n\" }\r\n"
		"[IO.File]::WriteAllText($ini, $content, [Text.UTF8Encoding]::new($false))\r\n";
	FILE* file = nullptr;
	if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || !file) return false;
	bool written = fwrite(script, 1, sizeof(script) - 1, file) == sizeof(script) - 1;
	fclose(file);
	return written;
}

bool install_game_files(HWND window) {
	std::wstring root;
	for (const auto& candidate : default_ut4_roots()) {
		if (is_valid_ut4_root(candidate)) {
			root = candidate;
			break;
		}
	}
	if (root.empty()) {
		set_status(L"Choose the UT4 installation folder...");
		BROWSEINFOW browse{};
		browse.hwndOwner = window;
		browse.lpszTitle = L"Choose the UT4 folder that contains Engine and UnrealTournament";
		browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
		PIDLIST_ABSOLUTE folder = SHBrowseForFolderW(&browse);
		wchar_t path[MAX_PATH]{};
		bool selected = folder && SHGetPathFromIDListW(folder, path);
		if (folder) CoTaskMemFree(folder);
		if (!selected) {
			set_status(L"Installation cancelled: a UT4 folder is required.");
			show_error(window, L"You must choose the UT4 installation folder. No game files were changed.");
			return false;
		}
		root = path;
	}

	if (!is_valid_ut4_root(root)) {
		set_status(L"Installation cancelled: the selected folder is not a UT4 installation.");
		show_error(window, L"The selected folder is not valid. Choose the UT4 installation folder that directly contains both the Engine and UnrealTournament folders.");
		return false;
	}
	g_game_root = root;
	g_game_path = root + L"\\Engine\\Binaries\\Win64\\UE4-Win64-Shipping.exe";
	if (GetFileAttributesW(g_game_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
		set_status(L"Installation cancelled: the UT4 executable is missing.");
		show_error(window, L"The selected folder does not contain the UT4 game executable.");
		return false;
	}

	set_status(L"Installing into the selected UT4 folder...");
	const std::wstring suffix = L"\\UnrealTournament\\Plugins\\NotForLicensees\\Vivox\\Binaries\\Win64\\vivoxsdk_x64.dll";
	struct GameFile { const wchar_t* name; std::wstring target; };
	const std::vector<GameFile> files{
		{L"vivoxsdk_x64.dll", root + suffix},
		{L"version.dll", root + L"\\Engine\\Binaries\\Win64\\version.dll"}};
	const std::wstring program_data = known_folder(FOLDERID_ProgramData, nullptr);
	const std::wstring recovery_root = factory_backup_root();
	const std::wstring recovery_directory = factory_backup_directory(root);
	if (program_data.empty() || recovery_root.empty() || recovery_directory.empty() ||
		!ensure_directory(program_data + L"\\UT4VoiceClient") || !ensure_directory(recovery_root) ||
		!ensure_directory(recovery_directory)) {
		show_error(window, L"Could not create the factory-file recovery storage. Installation was cancelled and no game files were changed."); return false;
	}
	for (const auto& file : files) {
		const std::wstring source = module_directory() + L"\\" + file.name;
		const std::wstring backup = file.target + L".original";
		const std::wstring recovery = recovery_directory + L"\\" + file.name;
		if (!migrate_legacy_factory_state(file.name, recovery)) {
			show_error(window, L"Could not migrate the existing factory-file recovery copy."); return false;
		}
		if (GetFileAttributesW(source.c_str()) == INVALID_FILE_ATTRIBUTES) {
			show_error(window, L"The package is missing a bundled voice DLL. Extract the complete updated ZIP."); return false;
		}
		std::wstring recovery_error;
		if (!save_original_state(file.target, backup, recovery, source, recovery_error)) {
			show_error(window, recovery_error.c_str()); return false;
		}
		if (!CopyFileW(source.c_str(), file.target.c_str(), FALSE)) {
			const DWORD code = GetLastError();
			const std::wstring message = std::wstring(L"Could not install ") + file.name +
				L" (Windows error " + std::to_wstring(code) +
				L"). Close UT4 and run this installer as administrator using your own Windows account. "
				L"Do not delete the original-file backups. Contact support with the error code.";
			show_error(window, message.c_str()); return false;
		}
	}
	return true;
}

bool is_game_running(std::wstring& error) {
	HANDLE processes = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (processes == INVALID_HANDLE_VALUE) { error = L"Could not check whether UT4 is running."; return true; }
	PROCESSENTRY32W entry{sizeof(entry)};
	bool running = false;
	bool enumerated = Process32FirstW(processes, &entry) != FALSE;
	if (enumerated) {
		do {
			if (_wcsicmp(entry.szExeFile, L"UE4-Win64-Shipping.exe") == 0 ||
				_wcsicmp(entry.szExeFile, L"UnrealTournament-Win64-Shipping.exe") == 0 ||
				_wcsicmp(entry.szExeFile, L"UnrealTournament.exe") == 0 ||
				_wcsicmp(entry.szExeFile, L"UE4.exe") == 0) {
				running = true;
				break;
			}
		} while (Process32NextW(processes, &entry));
	}
	CloseHandle(processes);
	if (!enumerated) { error = L"Could not check whether UT4 is running."; return true; }
	return running;
}

// Restores the game's original Vivox SDK and version.dll from the .original
// backups made by install_game_files, then removes the voice client's own
// files and desktop shortcuts.
bool revert_client_installation(const std::wstring& root, std::wstring& error) {
	if (!is_valid_ut4_root(root)) { error = L"The revert target is not a UT4 installation."; return false; }
	std::wstring running_error;
	if (is_game_running(running_error)) {
		error = running_error.empty() ? L"Close UT4 before reverting the voice client." : running_error;
		return false;
	}
	const std::wstring suffix = L"\\UnrealTournament\\Plugins\\NotForLicensees\\Vivox\\Binaries\\Win64\\vivoxsdk_x64.dll";
	struct GameFile { std::wstring target; const wchar_t* name; };
	const std::vector<GameFile> files{
		{root + suffix, L"vivoxsdk_x64.dll"},
		{root + L"\\Engine\\Binaries\\Win64\\version.dll", L"version.dll"}};
	const std::wstring program_data = known_folder(FOLDERID_ProgramData, nullptr);
	const std::wstring recovery_root = factory_backup_root();
	const std::wstring recovery_directory = factory_backup_directory(root);
	if (program_data.empty() || recovery_root.empty() || recovery_directory.empty() ||
		!ensure_directory(program_data + L"\\UT4VoiceClient") || !ensure_directory(recovery_root) ||
		!ensure_directory(recovery_directory)) {
		error = L"Could not access the factory-file recovery storage.";
		return false;
	}
	for (const auto& file : files) {
		const std::wstring backup = file.target + L".original";
		const std::wstring recovery = recovery_directory + L"\\" + file.name;
		if (!migrate_legacy_factory_state(file.name, recovery)) {
			error = L"Could not migrate the existing factory-file recovery copy.";
			return false;
		}
		const std::wstring replacement = module_directory() + L"\\" + file.name;
		if (!save_original_state(file.target, backup, recovery, replacement, error)) return false;
	}
	for (const auto& file : files) {
		const std::wstring recovery = recovery_directory + L"\\" + file.name;
		if (file_exists(recovery + L".absent")) {
			if (!delete_file_if_present(file.target)) {
				error = L"Could not remove a Voice Client DLL that was absent from the original game.";
				return false;
			}
		} else if (!CopyFileW(recovery.c_str(), file.target.c_str(), FALSE)) {
			error = L"Could not restore the original game files. Close UT4 and run this action as administrator.";
			return false;
		}
	}
	bool cleaned = true;
	const std::wstring directory = g_user_local_app_data + L"\\UT4VoiceClient";
	for (const wchar_t* name : {L"voice_login.exe", L"UT4VoiceClient-GUI-Installer.exe", L"Start-UT4Voice.ps1",
		L"Ensure-Voice-Ini.ps1", L"client-release.json", L"client-release.p7s", L"update-state.json", L"update.log",
		L"game-root.bin", L"version.dll", L"vivoxsdk_x64.dll", L"username.bin", L"password.bin", L"game-exchange-code.bin"}) {
		if (!delete_file_if_present(directory + L"\\" + name)) cleaned = false;
	}
	RemoveDirectoryW(directory.c_str());
	const std::wstring relay_directory = g_user_local_app_data + L"\\UT4VoiceRelay";
	if (!delete_file_if_present(relay_directory + L"\\relay-ticket.bin")) cleaned = false;
	if (!delete_file_if_present(relay_directory + L"\\relay-ticket.bin.transport-key")) cleaned = false;
	RemoveDirectoryW(relay_directory.c_str());
	const std::vector<std::wstring> desktops = desktop_directories();
	for (const auto& desktop : desktops) {
		for (const wchar_t* name : {L"UT4 Voice Account Setup.lnk", L"UT4 Voice Client.lnk", L"UT4 Friends.lnk", L"UT4 Voice Friends.lnk",
			L"UT4 Voice Client Uninstaller.lnk", L"UT4 Voice Host.lnk", L"Unreal Tournament 4 with Voice.lnk",
			L"UT4 Community Convergence Launcher.lnk", L"UT4 Convergence Account Setup.lnk", L"UT4 Convergence Friends.lnk", L"UT4 Convergence Uninstaller.lnk"}) {
			if (!delete_file_if_present(desktop + L"\\" + name)) cleaned = false;
		}
	}
	if (!desktops.empty()) {
		const std::wstring working_directory = root + L"\\Engine\\Binaries\\Win64";
		const std::wstring game = working_directory + L"\\UE4-Win64-Shipping.exe";
		const std::wstring shortcut = desktops.front() + L"\\Unreal Tournament 4.lnk";
		if (!create_shortcut(shortcut, game, L"UnrealTournament -epicapp=UnrealTournamentDev -epicenv=Prod -EpicPortal",
			L"Start Unreal Tournament 4", game, SW_SHOWNORMAL, working_directory)) cleaned = false;
	}
	for (const auto& desktop : desktops) notify_desktop_changed(desktop);
	if (!cleaned) {
		error = L"The original game files were restored, but some Voice Client files could not be removed. Close related programs and remove the remaining files manually.";
		return false;
	}
	return true;
}

bool is_nonempty_file(const std::wstring& path) {
	WIN32_FILE_ATTRIBUTE_DATA attributes{};
	if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes) ||
		(attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
	ULARGE_INTEGER size{};
	size.HighPart = attributes.nFileSizeHigh;
	size.LowPart = attributes.nFileSizeLow;
	return size.QuadPart > 0;
}

bool has_saved_voice_account() {
	return is_nonempty_file(g_user_local_app_data + L"\\UT4VoiceClient\\username.bin") &&
		is_nonempty_file(g_user_local_app_data + L"\\UT4VoiceClient\\password.bin");
}

// Applies a verified update package in place with staged, rollback-safe file
// replacement: every destination file is written beside its target with a
// unique suffix (and the previous file backed up) before any swap occurs, so
// a failure partway through restores every file to its pre-update state.
bool apply_client_update(const std::wstring& root, const std::wstring& package, std::wstring& error,
	bool check_running_process = true) {
	client_update::Payload payload;
	if (!is_valid_ut4_root(root) || !client_update::verify_package(package, error, &payload)) {
		if (error.empty()) error = L"The update target is not a UT4 installation.";
		return false;
	}
	std::wstring running_error;
	if (check_running_process && is_game_running(running_error)) {
		error = running_error.empty() ? L"Close UT4 before updating the voice client." : running_error;
		return false;
	}
	const std::wstring directory = g_user_local_app_data + L"\\UT4VoiceClient";
	if (!ensure_directory(directory)) { error = L"The installed client directory is unavailable."; return false; }
	std::vector<std::pair<std::wstring, std::wstring>> files{
		{L"version.dll", root + L"\\Engine\\Binaries\\Win64\\version.dll"},
		{L"vivoxsdk_x64.dll", root + L"\\UnrealTournament\\Plugins\\NotForLicensees\\Vivox\\Binaries\\Win64\\vivoxsdk_x64.dll"},
		{L"version.dll", directory + L"\\version.dll"},
		{L"vivoxsdk_x64.dll", directory + L"\\vivoxsdk_x64.dll"},
		{L"UT4VoiceClient-GUI-Installer.exe", directory + L"\\UT4VoiceClient-Uninstaller.exe"}};
	for (const auto& name : {L"voice_login.exe", L"Start-UT4Voice.ps1", L"client-release.json", L"client-release.p7s"})
		files.emplace_back(name, directory + L"\\" + name);
	const std::wstring suffix = L".voice-update-" + std::to_wstring(GetCurrentProcessId());
	std::vector<bool> existed;
	bool staged = true;
	for (const auto& file : files) {
		bool exists = GetFileAttributesW(file.second.c_str()) != INVALID_FILE_ATTRIBUTES;
		existed.push_back(exists);
		if (exists && !CopyFileW(file.second.c_str(), (file.second + suffix + L".bak").c_str(), TRUE)) {
			staged = false;
			break;
		}
		HANDLE output = CreateFileW((file.second + suffix).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (output == INVALID_HANDLE_VALUE) { staged = false; break; }
		const auto& bytes = payload.at(file.first);
		DWORD written = 0;
		bool saved = WriteFile(output, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
		CloseHandle(output);
		if (!saved) { staged = false; break; }
	}
	bool updated = staged;
	size_t applied = 0;
	if (staged) {
		for (const auto& file : files) {
			if (!MoveFileExW((file.second + suffix).c_str(), file.second.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
				updated = false;
				break;
			}
			++applied;
		}
	}
	bool restored = true;
	if (!updated) {
		while (applied > 0) {
			--applied;
			const auto& destination = files[applied].second;
			bool ok = existed[applied] ? MoveFileExW((destination + suffix + L".bak").c_str(),
				destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE : DeleteFileW(destination.c_str()) != FALSE;
			if (!ok) restored = false;
		}
		error = restored ? L"The update could not be installed. Close UT4 and retry; the previous installation was preserved." :
			L"The update failed and could not be fully rolled back. Backup files remain beside the client files. Reinstall the client before playing.";
	}
	for (const auto& file : files) {
		DeleteFileW((file.second + suffix).c_str());
		if (restored) DeleteFileW((file.second + suffix + L".bak").c_str());
	}
	return updated;
}

void launch_account_setup(HWND window);
bool start_account_setup_process(HANDLE* process_handle, std::wstring& error);

bool run_account_setup_and_wait(std::wstring& error) {
	HANDLE process = nullptr;
	if (!start_account_setup_process(&process, error)) return false;
	const DWORD wait_result = WaitForSingleObject(process, INFINITE);
	DWORD exit_code = 1;
	const bool completed = wait_result == WAIT_OBJECT_0 && GetExitCodeProcess(process, &exit_code);
	CloseHandle(process);
	if (!completed) {
		error = L"Windows could not wait for voice account setup to complete.";
		return false;
	}
	if (exit_code != 0 || !has_saved_voice_account()) {
		error = L"The update was installed, but voice account setup was not completed. Use the 'UT4 Convergence Account Setup' desktop shortcut to try again.";
		return false;
	}
	return true;
}

void install(HWND window) {
	if (SendMessageW(g_accept_check, BM_GETCHECK, 0, 0) != BST_CHECKED) {
		show_error(window, L"Please read and agree to the disclaimer before installing.");
		return;
	}
	std::wstring source = module_directory() + L"\\voice_login.exe";
	if (GetFileAttributesW(source.c_str()) == INVALID_FILE_ATTRIBUTES) {
		show_error(window, L"voice_login.exe is missing next to this installer. Extract the complete installer package and try again.");
		return;
	}
	std::wstring package_error;
	if (!client_update::verify_package(module_directory(), package_error)) {
		show_error(window, package_error.c_str());
		return;
	}
	std::wstring config_error;
	if (!initialize_relay_config(source, config_error)) {
		show_error(window, config_error.c_str());
		return;
	}
	if (!install_game_files(window)) return;
	g_install_dir = g_user_local_app_data + L"\\UT4VoiceClient";
	g_login_path = g_install_dir + L"\\voice_login.exe";
	set_status(L"Installing for this Windows user...");
	EnableWindow(g_install_button, FALSE);

	if (!ensure_directory(g_install_dir) || !copy_file(source, g_login_path)) {
		EnableWindow(g_install_button, TRUE);
		show_error(window, L"Could not install voice_login.exe. Check that your security software is not blocking the package and try again.");
		set_status(L"Installation failed.");
		return;
	}
	for (const auto& name : {L"Start-UT4Voice.ps1", L"client-release.json", L"client-release.p7s",
		L"version.dll", L"vivoxsdk_x64.dll"}) {
		if (!copy_file(module_directory() + L"\\" + name, g_install_dir + L"\\" + name)) {
			show_error(window, L"Could not install the client support files. Installation is incomplete.");
			return;
		}
	}
	if (!copy_file(module_directory() + L"\\UT4VoiceClient-GUI-Installer.exe",
		g_install_dir + L"\\UT4VoiceClient-Uninstaller.exe")) {
		show_error(window, L"Could not install the Voice Client uninstaller. Installation is incomplete.");
		return;
	}
	if (!write_voice_ini_patch_script(g_install_dir + L"\\Ensure-Voice-Ini.ps1")) {
		EnableWindow(g_install_button, TRUE);
		show_error(window, L"Could not install the UT4 voice configuration update script.");
		set_status(L"Installation incomplete.");
		return;
	}
	std::wstring shortcut_error;
	if (!create_client_shortcuts(g_game_root, shortcut_error)) {
		EnableWindow(g_install_button, TRUE);
		show_error(window, shortcut_error.c_str());
		set_status(L"Installation incomplete.");
		return;
	}

	set_status(L"Installation complete.");
	EnableWindow(g_install_button, FALSE);
	const int choice = MessageBoxW(window,
		L"UT4 Community Convergence Launcher was installed successfully.\n\nDo you want to run UT4 now?\n\n"
		L"Click Yes to open the account login screen. UT4 will start after login succeeds.\n\n"
		L"Click No to close the installer. You can use the desktop shortcuts later.",
		L"UT4 Community Convergence Launcher", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON1);
	if (choice == IDYES) {
		launch_account_setup(window);
	} else {
		DestroyWindow(window);
	}
}

bool start_account_setup_process(HANDLE* process_handle, std::wstring& error) {
	const std::wstring install_dir = g_user_local_app_data + L"\\UT4VoiceClient";
	const std::wstring login_path = install_dir + L"\\voice_login.exe";
	if (!file_exists(login_path)) {
		error = L"The installed voice account setup program is missing.";
		return false;
	}
	std::wstring command_line = L"\"" + login_path + L"\"";
	std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
	mutable_command.push_back(L'\0');
	STARTUPINFOW startup{sizeof(startup)};
	PROCESS_INFORMATION process{};
	LPVOID environment = nullptr;
	if (!CreateEnvironmentBlock(&environment, g_interactive_user_token, FALSE)) {
		error = L"Windows could not create the signed-in user's account-setup environment.";
		return false;
	}
	BOOL launched = CreateProcessWithTokenW(g_interactive_user_token, LOGON_WITH_PROFILE,
		login_path.c_str(), mutable_command.data(), CREATE_NEW_CONSOLE | CREATE_UNICODE_ENVIRONMENT,
		environment, install_dir.c_str(), &startup, &process);
	DestroyEnvironmentBlock(environment);
	if (!launched) {
		error = L"Windows could not start voice_login.exe as the signed-in desktop user.";
		return false;
	}
	CloseHandle(process.hThread);
	if (process_handle) *process_handle = process.hProcess;
	else CloseHandle(process.hProcess);
	return true;
}

bool start_game_process(std::wstring& error) {
	if (!file_exists(g_login_path) || !file_exists(g_game_path)) {
		error = L"The installed Voice Client or UT4 executable is missing.";
		return false;
	}
	std::wstring command_line = L"\"" + g_login_path + L"\" --launch-game \"" + g_game_path + L"\"";
	std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
	mutable_command.push_back(L'\0');
	STARTUPINFOW startup{sizeof(startup)};
	PROCESS_INFORMATION process{};
	LPVOID environment = nullptr;
	if (!CreateEnvironmentBlock(&environment, g_interactive_user_token, FALSE)) {
		error = L"Windows could not create the signed-in user's UT4 launch environment.";
		return false;
	}
	const BOOL launched = CreateProcessWithTokenW(g_interactive_user_token, LOGON_WITH_PROFILE,
		g_login_path.c_str(), mutable_command.data(), CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
		environment, g_install_dir.c_str(), &startup, &process);
	DestroyEnvironmentBlock(environment);
	if (!launched) {
		error = L"Windows could not start UT4 through the Voice Client.";
		return false;
	}
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return true;
}

void launch_account_setup(HWND window) {
	if (g_login_process) return;
	GetSystemTimeAsFileTime(&g_login_started_at);
	std::wstring error;
	if (!start_account_setup_process(&g_login_process, error)) {
		show_error(window, error.c_str());
		return;
	}
	set_status(L"Account setup is running. Complete the login window...");
	SetTimer(window, kLoginPollTimer, 250, nullptr);
}

void poll_account_setup(HWND window) {
	if (!g_login_process) return;
	DWORD exit_code = STILL_ACTIVE;
	if (!GetExitCodeProcess(g_login_process, &exit_code) || exit_code == STILL_ACTIVE) return;
	KillTimer(window, kLoginPollTimer);
	CloseHandle(g_login_process);
	g_login_process = nullptr;
	if (exit_code != 0) {
		set_status(L"Account setup failed. Correct the error shown in the login window and try again.");
		show_error(window, L"The UT4 account was not added. Account setup reported an error. Review the login window, then use the 'UT4 Convergence Account Setup' desktop shortcut to retry.");
		return;
	}
	if (!account_credentials_verified()) {
		set_status(L"Account setup could not be verified.");
		show_error(window, L"Account setup returned success, but the new encrypted ticket and relay credential could not be verified for this Windows user. The account was not marked as added.");
		return;
	}
	set_status(L"Account added. Starting UT4...");
	std::wstring error;
	if (!start_game_process(error)) {
		set_status(L"Account setup succeeded, but UT4 could not be started.");
		show_error(window, (error + L"\n\nUse the 'UT4 Community Convergence Launcher' desktop shortcut to start the game.").c_str());
		return;
	}
	DestroyWindow(window);
}

HWND add_control(const wchar_t* class_name, const wchar_t* text, DWORD style, int x, int y, int width, int height, HWND parent, int id) {
	HWND control = CreateWindowExW(0, class_name, text, style, x, y, width, height, parent,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
	if (control && g_font) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
	return control;
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
	switch (message) {
	case WM_CREATE: {
		g_font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
		g_title_font = CreateFontW(-28, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
		g_ut4_icon = find_ut4_icon();
		CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | WS_VISIBLE | SS_ICON,
			20, 18, 64, 64, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIconStatic)), GetModuleHandleW(nullptr), nullptr);
		HWND icon_control = GetDlgItem(window, kIconStatic);
		if (icon_control) SendMessageW(icon_control, STM_SETICON, reinterpret_cast<WPARAM>(g_ut4_icon), 0);
		HWND title = add_control(L"STATIC", L"UT4 Community Convergence", WS_CHILD | WS_VISIBLE,
			100, 22, 400, 40, window, 0);
		SendMessageW(title, WM_SETFONT, reinterpret_cast<WPARAM>(g_title_font), TRUE);
		add_control(L"STATIC", L"Launcher 1.0 - unofficial community software", WS_CHILD | WS_VISIBLE,
			103, 62, 400, 24, window, 0);
		add_control(L"STATIC", L"Disclaimer and important information", WS_CHILD | WS_VISIBLE,
			24, 100, 480, 24, window, 0);
		g_disclaimer_box = add_control(L"EDIT",
			L"This is unofficial community software and is not affiliated with or endorsed by Epic Games, Unreal Tournament, or Vivox.\r\n\r\n"
			L"The installer configures the automatic voice-chat helper for this Windows user, connecting it to this project's own ticket service. You are responsible for confirming that you trust this software and its operator before installing it. Installation replaces the game's Vivox SDK dependency and installs the mic-overlay DLL, preserving existing files as .original backups. Successful HTTPS account enrollment also provisions a transport credential and signed account ticket, protected on disk for this Windows user by DPAPI.\r\n\r\n"
			L"The installer does not collect your UT4 password. When you choose account setup, voice_login.exe sends your login to the UT4 master service and sends a one-time exchange code to the ticket service so it can issue your voice ticket. The password is masked, kept in memory only, and is not written by this installer.\r\n\r\n"
			L"Voice chat may transmit audio and account identifiers over the configured relay. Do not use this software if you do not agree to that arrangement. Review the project source and service operator's policies before proceeding.",
			WS_CHILD | WS_VISIBLE | WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
			24, 128, 480, 198, window, kDisclaimerBox);
		SendMessageW(g_disclaimer_box, EM_SETSEL, 0, 0);
		g_accept_check = add_control(L"BUTTON", L"I have read and agree to the disclaimer above.", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
			24, 336, 480, 28, window, kAcceptCheck);
		g_install_button = add_control(L"BUTTON", L"Install", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
			330, 380, 110, 34, window, kInstallButton);
		g_cancel_button = add_control(L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE,
			210, 380, 100, 34, window, kCancelButton);
		g_status_label = add_control(L"STATIC", L"Accept the disclaimer and click Install.", WS_CHILD | WS_VISIBLE,
			24, 424, 480, 28, window, kStatusLabel);
		return 0;
	}
	case WM_COMMAND:
		switch (LOWORD(wparam)) {
		case kInstallButton: install(window); return 0;
		case kCancelButton: DestroyWindow(window); return 0;
		default: break;
		}
		break;
	case WM_TIMER:
		if (wparam == kLoginPollTimer) poll_account_setup(window);
		return 0;
	case WM_CLOSE: DestroyWindow(window); return 0;
	case WM_DESTROY:
		KillTimer(window, kLoginPollTimer);
		if (g_login_process) CloseHandle(g_login_process);
		if (g_interactive_user_token) CloseHandle(g_interactive_user_token);
		if (g_ut4_icon) DestroyIcon(g_ut4_icon);
		if (g_font) DeleteObject(g_font);
		if (g_title_font) DeleteObject(g_title_font);
		PostQuitMessage(0);
		return 0;
	default: break;
	}
	return DefWindowProcW(window, message, wparam, lparam);
}

bool is_running_as_administrator() {
	SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
	PSID administrators = nullptr;
	if (!AllocateAndInitializeSid(&authority, 2, SECURITY_BUILTIN_DOMAIN_RID,
		DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &administrators)) {
		return false;
	}
	BOOL is_member = FALSE;
	BOOL checked = CheckTokenMembership(nullptr, administrators, &is_member);
	FreeSid(administrators);
	return checked && is_member;
}

bool relaunch_as_administrator() {
	wchar_t executable[MAX_PATH]{};
	DWORD length = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
	if (length == 0 || length >= ARRAYSIZE(executable)) return false;
	SHELLEXECUTEINFOW launch{sizeof(launch)};
	launch.lpVerb = L"runas";
	launch.lpFile = executable;
	launch.nShow = SW_SHOWNORMAL;
	return ShellExecuteExW(&launch) != FALSE;
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
	const std::wstring executable_name = [&]() {
		wchar_t path[MAX_PATH]{};
		DWORD length = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
		if (length == 0 || length >= ARRAYSIZE(path)) return std::wstring();
		std::wstring full(path, length);
		const size_t slash = full.find_last_of(L"\\/");
		return slash == std::wstring::npos ? full : full.substr(slash + 1);
	}();
	const bool uninstall_mode = _wcsicmp(executable_name.c_str(), L"UT4VoiceClient-Uninstaller.exe") == 0;
	if (!is_running_as_administrator()) {
		if (!relaunch_as_administrator()) {
			MessageBoxW(nullptr, L"Administrator permission is required to install files into the UT4 folder.",
				L"UT4 Community Convergence Launcher Installer", MB_OK | MB_ICONERROR);
			return 1;
		}
		return 0;
	}

	INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
	InitCommonControlsEx(&controls);
	CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	std::wstring user_error;
	if (!initialize_interactive_user(user_error)) {
		MessageBoxW(nullptr, user_error.c_str(), L"UT4 Community Convergence Launcher Installer", MB_OK | MB_ICONERROR);
		CoUninitialize();
		return 1;
	}

	if (uninstall_mode) {
		const int choice = MessageBoxW(nullptr,
			L"Are you sure you want to uninstall UT4 Community Convergence Launcher?\n\n"
			L"This restores UT4's factory game files, removes saved voice credentials and launcher shortcuts, and leaves the standard UT4 game shortcut available.",
			L"Uninstall UT4 Community Convergence Launcher", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
		if (choice != IDYES) {
			CloseHandle(g_interactive_user_token);
			CoUninitialize();
			return 0;
		}
		std::wstring root;
		if (!read_game_root(root) || !is_valid_ut4_root(root)) root.clear();
		if (root.empty()) {
			for (const auto& candidate : default_ut4_roots()) {
				if (is_valid_ut4_root(candidate)) { root = candidate; break; }
			}
		}
		if (root.empty()) {
			BROWSEINFOW browse{};
			browse.lpszTitle = L"Choose the UT4 folder that contains Engine and UnrealTournament";
			browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
			PIDLIST_ABSOLUTE folder = SHBrowseForFolderW(&browse);
			wchar_t selected[MAX_PATH]{};
			if (folder && SHGetPathFromIDListW(folder, selected)) root = selected;
			if (folder) CoTaskMemFree(folder);
		}
		std::wstring error;
		const bool removed = !root.empty() && revert_client_installation(root, error);
		if (removed) {
			const std::wstring uninstaller = g_user_local_app_data + L"\\UT4VoiceClient\\UT4VoiceClient-Uninstaller.exe";
			MoveFileExW(uninstaller.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
		}
		if (!removed) show_error(nullptr, error.empty() ? L"UT4 Community Convergence Launcher was not uninstalled." : error.c_str());
		CloseHandle(g_interactive_user_token);
		CoUninitialize();
		return removed ? 0 : 1;
	}

	int argument_count = 0;
	LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argument_count);
	if (arguments && argument_count == 3 && std::wstring(arguments[1]) == L"--update") {
		const std::wstring root = arguments[2];
		int result = 1;
		const int choice = MessageBoxW(nullptr,
			L"A new version of UT4 Community Convergence Launcher is available.\n\n"
			L"Click OK to install the update now.\n\n"
			L"Click Cancel to skip the update. UT4 will be restored to its factory settings, the launcher shortcuts will be removed, and a standard Unreal Tournament 4 desktop shortcut will remain.",
			L"UT4 Community Convergence Launcher - Update Required", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON1);
		if (choice == IDCANCEL) {
			std::wstring revert_error;
			if (revert_client_installation(root, revert_error)) {
				result = 3;
			} else {
				show_error(nullptr, revert_error.c_str());
			}
		} else {
			std::wstring error;
			bool updated = apply_client_update(root, module_directory(), error);
			result = updated ? 0 : 1;
			if (!updated) {
				show_error(nullptr, error.c_str());
			} else {
				std::wstring shortcut_error;
				if (!create_client_shortcuts(root, shortcut_error)) {
					show_error(nullptr, (L"The update was installed, but desktop shortcuts could not be updated. " + shortcut_error).c_str());
					result = 1;
				}
				if (!has_saved_voice_account()) {
					std::wstring setup_error;
					if (!run_account_setup_and_wait(setup_error)) {
						show_error(nullptr, setup_error.c_str());
						result = 2;
					}
				}
			}
		}
		LocalFree(arguments);
		CloseHandle(g_interactive_user_token);
		CoUninitialize();
		return result;
	}
	if (arguments && argument_count == 3 && std::wstring(arguments[1]) == L"--revert") {
		std::wstring error;
		bool reverted = revert_client_installation(arguments[2], error);
		if (reverted) {
			const std::wstring directory = g_user_local_app_data + L"\\UT4VoiceClient";
			DeleteFileW((directory + L"\\UT4VoiceClient-Uninstaller.exe").c_str());
			RemoveDirectoryW(directory.c_str());
		}
		LocalFree(arguments);
		if (!reverted) show_error(nullptr, error.c_str());
		CloseHandle(g_interactive_user_token);
		CoUninitialize();
		return reverted ? 0 : 1;
	}
	if (arguments) LocalFree(arguments);

	WNDCLASSW window_class{};
	window_class.lpfnWndProc = window_proc;
	window_class.hInstance = instance;
	window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
	window_class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
	window_class.lpszClassName = L"UT4VoiceClientGuiInstaller";
	RegisterClassW(&window_class);

	HWND window = CreateWindowExW(WS_EX_APPWINDOW, window_class.lpszClassName,
		L"UT4 Community Convergence Launcher Installer", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
		CW_USEDEFAULT, CW_USEDEFAULT, 550, 505, nullptr, nullptr, instance, nullptr);
	if (!window) {
		CloseHandle(g_interactive_user_token);
		g_interactive_user_token = nullptr;
		CoUninitialize();
		return 1;
	}
	ShowWindow(window, show_command);
	UpdateWindow(window);

	MSG message{};
	while (GetMessageW(&message, nullptr, 0, 0) > 0) {
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
	CoUninitialize();
	return static_cast<int>(message.wParam);
}
