// Game > Save data: import a save from Dolphin or a console, and export the game's saves to
// .gci files. The work is save_data.h's; this is the page. An import restarts the game
// (overlay::reset_console), since a running game keeps its own copy of the card's directory
// and would write it back over the import.
#include "overlay.h"
#include "menu.h"
#include "save_data.h"
#include <SDL.h>
#include "imgui.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#ifdef _WIN32
#include <SDL_syswm.h>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#endif

namespace overlay {
namespace {

constexpr const char* kPath = "Game/Save data";
constexpr const char* kExportDir = "saves/export";

char s_source[1024];
std::string s_status;
bool s_status_bad = false;
std::string s_question;  // menu::ask keeps the pointer
std::vector<card::Save> s_saves;
std::string s_card_err;
uint32_t s_listed = 0;

void status(const std::string& text, bool bad) {
    s_status = text;
    s_status_bad = bad;
}

void refresh_list() {
    s_card_err.clear();
    if (!save_data::list(save_data::card_path(), s_saves, s_card_err)) s_saves.clear();
    s_listed = SDL_GetTicks() | 1;
}

void do_import() {
    const save_data::Report r = save_data::import(save_data::card_path(), {s_source}, true);
    if (r.result != save_data::Report::Imported) {
        status(r.message, true);
        refresh_list();
        return;
    }
    fprintf(stderr, "[save data] %s Backup: %s\n", r.message.c_str(), r.backup.empty() ? "none" : r.backup.c_str());
    fflush(stderr);
    reset_console();  // the game starts again on the new card
}

void start_import() {
    if (!*s_source) {
        status("Choose a file or a folder first.", true);
        return;
    }
    const save_data::Report r = save_data::import(save_data::card_path(), {s_source}, false, false);
    std::string names;
    if (r.result == save_data::Report::NeedsReplace) {
        for (const std::string& n : r.replaced) names += (names.empty() ? "" : ", ") + n;
        s_question = "Your memory card already has " + names +
                     ". Replace it with the save you chose? Your card is backed up first, and the game restarts.";
    } else if (r.result == save_data::Report::Imported) {
        for (const std::string& n : r.added) names += (names.empty() ? "" : ", ") + n;
        s_question = "Import " + names + "? Your card is backed up first, and the game restarts to load it.";
    } else {
        status(r.message, true);
        return;
    }
    menu::ask(s_question.c_str(), do_import);
}

void do_export() {
    std::vector<std::string> written;
    std::string err;
    if (!save_data::export_gci(save_data::card_path(), kExportDir, written, err)) {
        status("Export failed: " + err + ".", true);
        return;
    }
    std::string names;
    for (const std::string& w : written)
        names += (names.empty() ? "" : ", ") + w.substr(w.find_last_of("/\\") + 1);
    status("Exported " + names + " to " + kExportDir + ".", false);
}

#ifdef _WIN32
std::string utf8(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

// Windows' own Open dialog, starting in Dolphin's GC folder (Documents\Dolphin Emulator\GC)
// when there is one. The game is paused while it is open.
void browse() {
    wchar_t file[1024] = L"";
    wchar_t start[MAX_PATH] = L"";
    std::wstring start_dir;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, start))) {
        start_dir = std::wstring(start) + L"\\Dolphin Emulator\\GC";
        if (GetFileAttributesW(start_dir.c_str()) == INVALID_FILE_ATTRIBUTES) start_dir.clear();
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (window() && SDL_GetWindowWMInfo(window(), &wm)) ofn.hwndOwner = wm.info.win.window;
    ofn.lpstrFilter = L"Saves and memory cards (*.gci, *.gcs, *.sav, *.raw)\0*.gci;*.gcs;*.sav;*.raw\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)(sizeof(file) / sizeof(file[0]));
    ofn.lpstrInitialDir = start_dir.empty() ? nullptr : start_dir.c_str();
    ofn.lpstrTitle = L"Import a save";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (GetOpenFileNameW(&ofn)) {
        snprintf(s_source, sizeof(s_source), "%s", utf8(file).c_str());
        status("", false);
    }
}
#endif

void draw() {
    if (!save_data::playing_on_card()) {
        ImGui::TextWrapped("This run plays on a copy of the memory card (a replay or a netplay session). "
                           "Import and export work on your own card: use them in a normal run.");
        return;
    }
    const uint32_t now = SDL_GetTicks() | 1;
    if (!s_listed || now - s_listed > 2000) refresh_list();

    ImGui::TextWrapped("Memory card: %s", save_data::card_path().c_str());
    if (!s_card_err.empty()) ImGui::TextWrapped("It cannot be read: %s.", s_card_err.c_str());
    else if (s_saves.empty()) ImGui::TextDisabled("No save of this game is on it.");
    for (const card::Save& s : s_saves) ImGui::BulletText("%s (%u blocks)", s.name().c_str(), s.block_count());

    ImGui::SeparatorText("Import");
    ImGui::TextWrapped("Bring a save from Dolphin or from a console: a .gci, .gcs or .sav file, a GCI folder, or a "
                       "whole memory card (such as MemoryCardA.USA.raw). Only this game's saves are copied. Your card "
                       "is backed up first, and the game restarts to load the save.");
    ImGui::SetNextItemWidth(-ImGui::GetFontSize() * 8.0f);
    ImGui::InputTextWithHint("##source", "File or folder", s_source, sizeof(s_source));
#ifdef _WIN32
    ImGui::SameLine();
    if (ImGui::Button("Browse...")) browse();
#endif
    if (ImGui::Button("Import")) start_import();

    ImGui::SeparatorText("Export");
    ImGui::TextWrapped("Writes this game's saves as .gci files to %s, for Dolphin's GCI folder or its Memory Card "
                       "Manager.", kExportDir);
    if (ImGui::Button("Export")) do_export();

    if (!s_status.empty()) {
        ImGui::Spacing();
        if (s_status_bad) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.55f, 0.45f, 1.0f));
        ImGui::TextWrapped("%s", s_status.c_str());
        if (s_status_bad) ImGui::PopStyleColor();
    }
}

const bool s_page = [] {
    add_draw(kPath, draw);
    return true;
}();

}  // namespace
}  // namespace overlay
