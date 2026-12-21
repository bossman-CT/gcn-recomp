// Game > Save data: back up the memory card and restore a backup, import a save from Dolphin
// or a console, and export the game's saves to .gci files. The work is save_data.h's; this is
// the page. An import or a restore restarts the game (overlay::reset_console), since a running
// game keeps its own copy of the card's directory, and the emulated card its whole image, and
// would write them back over the new card (save_data.h says why a restart is the safe way).
#include "overlay.h"
#include "menu.h"
#include "save_data.h"
#include "settings.h"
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
std::string s_backup_status;  // what the last backup, restore or delete did
bool s_backup_status_bad = false;
std::string s_question;  // menu::ask keeps the pointer
std::string s_target;    // the backup a Restore or Delete question is about
std::vector<save_data::Backup> s_backups;
std::vector<card::Save> s_saves;
std::string s_card_err;
uint32_t s_listed = 0;

void status(const std::string& text, bool bad) {
    s_status = text;
    s_status_bad = bad;
}

void backup_status(const std::string& text, bool bad) {
    s_backup_status = text;
    s_backup_status_bad = bad;
}

void refresh_list() {
    s_card_err.clear();
    if (!save_data::list(save_data::card_path(), s_saves, s_card_err)) s_saves.clear();
    s_listed = SDL_GetTicks() | 1;
    s_backups = save_data::list_backups(save_data::card_path());
}

std::string when_text(time_t t) {
    if (!t) return "Unknown time";
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", localtime(&t));
    return buf;
}

const char* kind_text(const save_data::Backup& b) {
    if (b.kind == "manual") return "Made by you";
    if (b.kind == "start") return "Game start";
    if (b.kind == "import") return "Before an import";
    if (b.kind == "restore") return "Before a restore";
    if (b.kind == "unlock") return "Before an unlock";
    if (b.kind == "route") return "Before a route save";
    if (b.kind == "backup") return "Older backup";
    return b.kind.c_str();
}

const save_data::Backup* find_backup(const std::string& name) {
    for (const save_data::Backup& b : s_backups)
        if (b.name == name) return &b;
    return nullptr;
}

void do_backup() {
    const save_data::BackupResult r = save_data::back_up(save_data::card_path(), "manual", false);
    if (!r.ok) backup_status("The backup failed: " + r.err + ".", true);
    else if (r.path.empty()) backup_status("There is no memory card yet, so there is nothing to back up.", true);
    else backup_status("Backed up to " + r.path + ".", false);
    refresh_list();
}

void do_restore() {
    std::string safety, err;
    if (!save_data::restore(save_data::card_path(), s_target, safety, err)) {
        // Once the card is backed up, the write may have begun: say where the copy is.
        backup_status("Restore failed: " + err + ". " +
                          (safety.empty() ? "The card was not changed." : "The card as it was is in " + safety + "."),
                      true);
        refresh_list();
        return;
    }
    fprintf(stderr, "[save data] restored %s. The card as it was: %s\n", s_target.c_str(),
            safety.empty() ? "no card before" : safety.c_str());
    fflush(stderr);
    reset_console();  // the game starts again on the restored card
}

void do_delete() {
    std::string err;
    if (save_data::remove_backup(save_data::card_path(), s_target, err)) backup_status("Deleted " + s_target + ".", false);
    else backup_status("Delete failed: " + err + ".", true);
    refresh_list();
}

void ask_restore(const save_data::Backup& b) {
    s_target = b.name;
    s_question = "Restore the card from " + when_text(b.when) + "? The game restarts on it. Progress you have not " +
                 "saved is lost. The card as it is now is backed up first.";
    menu::ask(s_question.c_str(), do_restore);
}

void ask_delete(const save_data::Backup& b) {
    s_target = b.name;
    s_question = "Delete the backup from " + when_text(b.when) + "? This cannot be undone.";
    menu::ask(s_question.c_str(), do_delete);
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

bool on_card() { return save_data::playing_on_card(); }

void colored_text(const std::string& text, bool bad) {
    if (bad) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.55f, 0.45f, 1.0f));
    ImGui::TextWrapped("%s", text.c_str());
    if (bad) ImGui::PopStyleColor();
}

void draw_card() {
    if (!on_card()) {
        ImGui::TextWrapped("This run plays on a copy of the memory card (a replay or a netplay session). "
                           "Backups, import and export work on your own card: use them in a normal run.");
        return;
    }
    const uint32_t now = SDL_GetTicks() | 1;
    if (!s_listed || now - s_listed > 2000) refresh_list();

    ImGui::TextWrapped("Memory card: %s", save_data::card_path().c_str());
    if (!s_card_err.empty()) ImGui::TextWrapped("It cannot be read: %s.", s_card_err.c_str());
    else if (s_saves.empty()) ImGui::TextDisabled("No save of this game is on it.");
    for (const card::Save& s : s_saves) ImGui::BulletText("%s (%u blocks)", s.name().c_str(), s.block_count());
    if (!s_saves.empty()) ImGui::TextWrapped("Now: %s", save_data::summarize(s_saves).c_str());
}

void draw_backups_head() {
    if (!on_card()) return;
    ImGui::SeparatorText("Backups");
    ImGui::TextWrapped("A backup is a copy of your whole memory card. It goes in %s. The game makes one when it "
                       "starts, and before an import, a restore or an unlock.",
                       save_data::backups_dir(save_data::card_path()).c_str());
    ImGui::TextWrapped("Restore puts a backup on the card and restarts the game. Progress you did not save is lost, "
                       "so restore from the title screen if you can. The card as it is now is backed up first, so "
                       "you can undo a restore.");
    if (ImGui::Button("Back up now")) do_backup();
}

void draw_backups_list() {
    if (!on_card()) return;
    if (!s_backup_status.empty()) colored_text(s_backup_status, s_backup_status_bad);
    if (s_backups.empty()) {
        ImGui::TextDisabled("No backups yet.");
        return;
    }
    const float em = ImGui::GetFontSize();
    if (ImGui::BeginTable("##backups", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
        ImGui::TableSetupColumn("When", ImGuiTableColumnFlags_WidthFixed, em * 10.5f);
        ImGui::TableSetupColumn("Card", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed, em * 11.0f);
        for (size_t i = 0; i < s_backups.size(); i++) {
            const save_data::Backup b = s_backups[i];  // a copy: a question below may refresh the list
            ImGui::PushID((int)i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(when_text(b.when).c_str());
            ImGui::TextDisabled("%s", kind_text(b));
            ImGui::TableNextColumn();
            if (b.usable) ImGui::TextWrapped("%s", b.summary.c_str());
            else colored_text(b.summary + ". It cannot be restored.", true);
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!b.usable);
            if (ImGui::Button("Restore")) ask_restore(b);
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Delete")) ask_delete(b);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

void draw_import_export() {
    if (!on_card()) return;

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
        colored_text(s_status, s_status_bad);
    }
}

// The entries of the section keep the order they are made in.
const bool s_page = [] {
    add_draw(kPath, draw_card);
    add_draw(kPath, draw_backups_head);
    settings::slider("saves.backups_keep", kPath, "Automatic backups to keep", 10, 1, 50)
                  .help("The game backs the card up when it starts and before an import, a restore or an unlock. "
                        "Beyond this number, the oldest of these are deleted. Backups you make with Back up now "
                        "are never deleted by the game.")
                  .visible_if(on_card);
    add_draw(kPath, draw_backups_list);
    add_draw(kPath, draw_import_export);
    return true;
}();

}  // namespace
}  // namespace overlay
