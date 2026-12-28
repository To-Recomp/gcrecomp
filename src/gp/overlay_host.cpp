// SPDX-License-Identifier: MIT
//
// The settings overlay's host for the GameCube runtime: lists the devices, captures a key or a button for a rebinding,
// suspends the pad while the menu is open, re-reads the files the runtime applies live when the overlay writes one, and
// fills the pages only the runtime can (capture, memory card, cheats, help) from features.h and card_tools.h. The overlay
// itself (To-Recomp/overlay) is console-agnostic and knows nothing of the GameCube; every option these pages show is a
// setting of the manifest, so the rows here only describe state and start actions.
#include "overlay_glue.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>

#include "card_tools.h"
#include "diag.h"
#include "gp_internal.h"
#include "runtime_features.h"
#include "sysstats.h"
#include "gcrecomp/audio/audio_sink.h"
#include "gcrecomp/gp/bindings.h"
#include "torecomp/overlay/overlay.h"

namespace gcrecomp::gp::overlay_glue {
namespace {

namespace ov = torecomp::overlay;
namespace fs = std::filesystem;
using Row = ov::HostRow;
using Kind = ov::HostRow::Kind;

std::string toml_quote(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

std::string format_time(std::time_t t) {
    char buf[40];
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tm);
    return buf;
}

std::string format_duration(double seconds) {
    const long total = long(seconds);
    char buf[48];
    std::snprintf(buf, sizeof buf, "%ld h %02ld", total / 3600, total / 60 % 60);
    return buf;
}

class GameCubeHost final : public ov::Host {
public:
    explicit GameCubeHost(settings::Store& store) : store_(store) {}

    ov::Overlay* overlay = nullptr;  // set once the overlay exists: the rows that keep state write through its Instance

    // ---- the pages -------------------------------------------------------------------------------------------------
    std::vector<std::string> pages() override { return {"capture", "memory-card", "cheats", "help"}; }

    std::vector<ov::HostSection> sections(const std::string& page) override {
        if (page == "capture") return capture_page();
        if (page == "memory-card") return card_page();
        if (page == "cheats") return cheats_page();
        if (page == "help") return help_page();
        return {};
    }

    void row_text(const std::string& page, const std::string& row, const std::string& text) override {
        if (page == "capture" && row == "ffmpeg") {
            write_key("capture/ffmpeg", text.empty() ? "ffmpeg" : text);
        } else if (page == "cheats") {
            if (row == "new-name") new_name_ = text;
            else if (row == "new-code") new_code_ = text;
        }
    }

    void row_event(const std::string& page, const std::string& row, int value) override {
        namespace f = features;
        if (row.rfind("dir:", 0) == 0) {
            dir_event(row.substr(4), value);
            return;
        }
        if (page == "capture") {
            if (row == "shot") f::request_screenshot();
            else if (row == "video") f::toggle_recording();
        } else if (page == "memory-card") {
            card_event(row);
        } else if (page == "cheats") {
            if (row.rfind("cheat:", 0) == 0) set_cheat(row.substr(6), value != 0);
            else if (row.rfind("delete:", 0) == 0) delete_cheat(row.substr(7));
            else if (row == "add") add_cheat();
        } else if (page == "help") {
            if (row == "bug") {
                input::request_diagnostic_bundle("report");
                note_ = fr() ? "Rapport demandé : la prochaine image est enregistrée dans " + diag::output_dir()
                             : "Report asked for: the next frame is recorded in " + diag::output_dir();
            }
        }
    }

    bool can_restart() override { return features::can_restart(); }
    void restart() override {
        features::request_restart();
        quit_ = true;
    }

    // ---- devices and the rest of the Host --------------------------------------------------------------------------
    std::vector<std::string> list(const std::string& name) override {
        if (name == "audio.devices") return audio::list_playback_devices();
        if (name == "gamepads") return input::connected_gamepads();
        if (name == "display.refresh_rates") {
            std::vector<std::string> out;
            for (int hz : renderer::display_refresh_rates()) out.push_back(std::to_string(hz) + " Hz");
            return out;
        }
        return {};
    }

    // The overlay wrote a file: the runtime re-reads what it applies live (volume, window mode...) and its bindings.
    void changed(const ov::Setting&) override {
        store_.reload();
        input::reload_bindings();
    }

    void begin_capture(bool pad) override { input::begin_capture(!pad); }
    bool capturing() override { return input::capturing(); }
    bool poll_capture(std::string& name) override { return input::poll_capture(name); }
    void cancel_capture() override { input::cancel_capture(); }
    void set_suspended(bool suspended) override { input::set_suspended(suspended); }
    bool take_toggle_request() override { return input::take_overlay_request(); }
    void quit() override { quit_ = true; }

    // The figures of the detailed statistics: the renderer's (the graphics card's time, the draws, the textures, the video memory) and the process's (the processor,
    // the memory). What cannot be measured here is left out.
    bool stats(ov::HostStats& out) override {
        const renderer::Snapshot r = renderer::stats_snapshot();
        const sysstats::Usage u = sysstats::sample();
        out.game_fps = r.game_fps;
        char buf[96];
        if (r.internal_w > 0 && r.window_w > 0) {
            std::snprintf(buf, sizeof buf, "%dx%d > %dx%d", r.internal_w, r.internal_h, r.window_w, r.window_h);
            out.render = buf;
        }
        const auto add = [&](std::string label, std::string value, float fraction = -1.0f) { out.rows.push_back({std::move(label), std::move(value), fraction}); };
        if (r.gpu_busy >= 0.0) add("GPU", pct(r.gpu_busy) + " · " + num(r.gpu_ms_per_frame, 1) + " ms", float(r.gpu_busy));
        if (u.valid) {
            const double whole = u.process / double(u.cores);
            std::string v = pct(whole);
            if (u.machine >= 0.0) v += " · PC " + pct(u.machine);
            add("CPU", v, float(whole));
            if (u.busiest >= 0.0) add(T("Busiest thread", "Thread le plus chargé"), u.busiest_name + " " + pct(u.busiest), float(std::min(u.busiest, 1.0)));
        }
        if (u.rss_bytes > 0) add("RAM", gigabytes(double(u.rss_bytes) / (1024.0 * 1024.0 * 1024.0)));
        if (r.vram_total_mb > 0 && r.vram_free_mb >= 0) {
            const double used = std::max(0.0, double(r.vram_total_mb - r.vram_free_mb));
            add("VRAM", gigabytes(used / 1024.0) + " / " + gigabytes(double(r.vram_total_mb) / 1024.0), float(std::min(used / double(r.vram_total_mb), 1.0)));
        } else if (r.vram_free_mb >= 0) {
            add("VRAM", gigabytes(double(r.vram_free_mb) / 1024.0) + T(" free", " libres"));
        }
        if (r.draws_per_frame >= 0.0) add(T("Draw calls", "Appels de dessin"), num(r.draws_per_frame, 0) + T(" / frame", " / image"));
        if (r.textures > 0) add(T("Textures kept", "Textures gardées"), std::to_string(r.textures));
        if (r.interp_rate > 1.001) add(T("Interpolation", "Interpolation"), "x" + num(r.interp_rate, 1) + " (" + std::to_string(r.target_hz) + " Hz)");
        return true;
    }

    // Once a minute the play time goes to settings.toml, where the Help page and the next run read it.
    void tick() {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_play_write_ < std::chrono::seconds(60) || !overlay) return;
        last_play_write_ = now;
        char text[32];
        std::snprintf(text, sizeof text, "%.0f", features::play_seconds());
        std::string error;
        overlay->instance().set_raw("main", "play/seconds", text, error);
    }

    bool quit_ = false;

private:
    bool fr() const {
        if (!overlay) return false;
        const auto language = overlay->instance().raw("main", "overlay/language");
        return language && *language == "\"fr\"";
    }
    // The runtime's own rows are in the overlay's language: English or French.
    std::string T(const char* en, const char* french) const { return fr() ? french : en; }
    // A figure with `decimals` decimals (a comma in French), a share ("34 %" in French, "34%" otherwise), a size in gigabytes (Go in French).
    std::string num(double v, int decimals) const {
        char buf[48];
        std::snprintf(buf, sizeof buf, "%.*f", decimals, v);
        std::string s = buf;
        if (fr()) std::replace(s.begin(), s.end(), '.', ',');
        return s;
    }
    std::string pct(double fraction) const { return num(fraction * 100.0, 0) + (fr() ? " %" : "%"); }
    std::string gigabytes(double gb) const { return num(gb, 1) + (fr() ? " Go" : " GB"); }

    Row info(std::string id, std::string label, std::string value, std::string help = {}) const {
        Row r;
        r.kind = Kind::Info;
        r.id = std::move(id), r.label = std::move(label), r.value = std::move(value), r.help = std::move(help);
        return r;
    }
    Row buttons(std::string id, std::string label, std::vector<std::string> names, std::string help = {}, std::string value = {}) const {
        Row r;
        r.kind = Kind::Buttons;
        r.id = std::move(id), r.label = std::move(label), r.buttons = std::move(names), r.help = std::move(help), r.value = std::move(value);
        return r;
    }

    // ---- folders ---------------------------------------------------------------------------------------------------
    // The folders the runtime uses: a row shows where one is (the path the files really go to) and opens it or puts it back to
    // its default (`<data>/name`). A different folder is a line of settings.toml.
    struct Folder {
        const char* id;
        const char* key;       // settings.toml key
        const char* fallback;  // the default's name under the data folder
    };
    static constexpr Folder kFolders[] = {{"shots", "capture/screenshot_dir", "screenshots"}, {"videos", "capture/video_dir", "videos"},
                                          {"import", "memory_card/import_dir", "import"},    {"export", "memory_card/export_dir", "export"},
                                          {"cheats", "cheats/folder", "cheats"}};
    static const Folder* folder_of(const std::string& id) {
        for (const Folder& f : kFolders)
            if (id == f.id) return &f;
        return nullptr;
    }
    std::string folder_path(const Folder& f) const {
        const settings::Values v = store_.values();
        const std::string id = f.id;
        const std::string& set = id == "shots" ? v.capture.screenshot_dir : id == "videos" ? v.capture.video_dir : id == "import" ? v.memory_card.import_dir
                                 : id == "export" ? v.memory_card.export_dir : v.cheats.folder;
        return features::resolve_dir(set, store_.data_dir(), f.fallback);
    }
    Row folder_row(const char* id, std::string label, std::string help = {}) const {
        const Folder* f = folder_of(id);
        const std::string path = f ? folder_path(*f) : std::string();
        return buttons(std::string("dir:") + id, std::move(label), {T("Open", "Ouvrir"), T("Default", "Par défaut")}, help.empty() ? path : help + " · " + path);
    }
    void dir_event(const std::string& id, int button) {
        const Folder* f = folder_of(id);
        if (!f) return;
        if (button == 1) {
            write_key(f->key, "");
            return;
        }
        const std::string path = folder_path(*f);
        std::error_code ec;
        fs::create_directories(path, ec);
        std::string url = fs::path(path).generic_string();
        if (url.empty() || url.front() != '/') url.insert(0, "/");
        if (!SDL_OpenURL(("file://" + url).c_str())) note_ = std::string(SDL_GetError());
    }
    // Writes one settings.toml string through the overlay's own writer, then lets the runtime read it.
    void write_key(const char* key, const std::string& value) {
        if (!overlay) return;
        std::string error;
        if (overlay->instance().set_raw("main", key, toml_quote(value), error)) store_.reload();
        else note_ = error;
    }

    // ---- capture ---------------------------------------------------------------------------------------------------
    std::vector<ov::HostSection> capture_page() {
        const features::CaptureStatus c = features::capture_status();
        const settings::Values v = store_.values();
        ov::HostSection take;
        take.title = T("Take a capture", "Faire une capture");
        take.first = true;  // what the player comes for, above the keys and folders
        take.rows.push_back(buttons("shot", T("Screenshot", "Capture d'écran"), {T("Take", "Prendre")}, c.screenshot_dir, v.capture.screenshot_key));
        take.rows.push_back(buttons("video", T("Video recording", "Enregistrement vidéo"), {c.recording ? T("Stop", "Arrêter") : T("Start", "Démarrer")},
                                    c.video_dir, v.capture.video_key));
        if (!c.message.empty()) take.rows.push_back(info("message", T("Last capture", "Dernière capture"), c.message));
        take.note = T("The sound is not recorded. The keys and the quality are set above.", "Le son n'est pas enregistré. Les touches et la qualité se règlent plus haut.");
        ov::HostSection where;
        where.title = T("Folders and encoder", "Dossiers et encodeur");
        where.rows.push_back(folder_row("shots", T("Screenshots", "Captures d'écran")));
        where.rows.push_back(folder_row("videos", T("Videos", "Vidéos")));
        Row ff;
        ff.kind = Kind::Text;
        ff.id = "ffmpeg";
        ff.label = T("ffmpeg program", "Programme ffmpeg");
        ff.help = T("A name looked up in the PATH, or a full path.", "Un nom cherché dans le PATH, ou un chemin complet.");
        ff.value = v.capture.ffmpeg;
        where.rows.push_back(std::move(ff));
        const std::string encoder = features::video_encoder();
        where.rows.push_back(info("encoder", T("Video encoder", "Encodeur vidéo"),
                                  encoder.empty() ? T("ffmpeg not found", "ffmpeg introuvable") : encoder == "-" ? T("no H.264 or MPEG-4 encoder", "aucun encodeur H.264 ni MPEG-4") : encoder));
        return {take, where};
    }

    // ---- memory card -----------------------------------------------------------------------------------------------
    struct CardCache {
        std::chrono::steady_clock::time_point at{};
        std::string path;
        card_tools::Summary summary;
    } card_cache_;

    const card_tools::Summary& card_summary(const std::string& path) {
        const auto now = std::chrono::steady_clock::now();
        if (card_cache_.path != path || now - card_cache_.at > std::chrono::seconds(2)) {
            card_cache_.summary = card_tools::summarize(path);
            card_cache_.path = path;
            card_cache_.at = now;
        }
        return card_cache_.summary;
    }

    std::string import_dir() const { return features::resolve_dir(store_.values().memory_card.import_dir, store_.data_dir(), "import"); }
    std::string export_dir() const { return features::resolve_dir(store_.values().memory_card.export_dir, store_.data_dir(), "export"); }
    std::string backup_dir() const { return features::resolve_dir("", store_.data_dir(), "backups"); }

    std::vector<ov::HostSection> card_page() {
        std::vector<ov::HostSection> out;
        const std::string path = card_image_path();
        if (path.empty()) {
            ov::HostSection none;
            none.note = T("This game has no memory card file: nothing to show.", "Ce jeu n'a pas de fichier de carte mémoire : rien à afficher.");
            return {none};
        }
        const card_tools::Summary& s = card_summary(path);
        ov::HostSection card;
        card.title = T("Memory card, slot A", "Carte mémoire du port A");
        std::string state;
        if (!s.ok) state = s.error;
        else if (!s.formatted) state = T("not formatted", "non formatée");
        else state = T("formatted", "formatée") + std::string(" · ") + std::to_string(s.saves.size()) + " " + T("save(s)", "sauvegarde(s)") + " · " +
                     std::to_string(s.free_blocks) + " " + T("free blocks", "blocs libres");
        card.rows.push_back(info("card", T("Card", "Carte"), state, path));
        card.rows.push_back(buttons("export-card", T("Whole card (Dolphin .raw)", "Carte complète (Dolphin .raw)"), {T("Export", "Exporter")},
                                    T("In the export folder, in Dolphin's .raw format.", "Dans le dossier d'export, au format Dolphin .raw.")));
        if (!note_.empty()) card.rows.push_back(info("last", T("Last action", "Dernière action"), note_));
        out.push_back(std::move(card));

        if (s.ok && !s.saves.empty()) {
            ov::HostSection saves;
            saves.title = T("Saves on the card", "Sauvegardes de la carte");
            for (const card_tools::Save& save : s.saves) {
                const std::time_t unix_time = std::time_t(save.time) + 946684800;  // the card counts from 2000-01-01
                saves.rows.push_back(buttons("save:" + std::to_string(save.file_no), save.name, {T("Export .gci", "Exporter .gci")},
                                             save.game_code + " · " + std::to_string(save.blocks) + " " + T("blocks", "blocs") + " · " + format_time(unix_time)));
            }
            saves.note = T("A save is exported to the export folder as a .gci file.", "Une sauvegarde est exportée dans le dossier d'export, en fichier .gci.");
            out.push_back(std::move(saves));
        }

        ov::HostSection import;
        import.title = T("Import saves", "Importer des sauvegardes");
        int waiting = 0;
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(import_dir(), ec)) {
            std::string ext = entry.path().extension().string();
            for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (ext == ".gci") ++waiting;
        }
        import.rows.push_back(info("waiting", T("Waiting in the import folder", "En attente dans le dossier d'import"),
                                   waiting ? std::to_string(waiting) + " .gci" : T("none", "aucun")));
        import.rows.push_back(folder_row("import", T("Import folder", "Dossier d'import")));
        import.rows.push_back(folder_row("export", T("Export folder", "Dossier d'export")));
        import.note = T("The .gci files of the import folder are put on the card at the next start.",
                        "Les fichiers .gci du dossier d'import sont mis sur la carte au prochain démarrage.");
        out.push_back(std::move(import));

        ov::HostSection backups;
        backups.title = T("Card backups", "Sauvegardes de la carte");
        const auto list = card_tools::list_backups(backup_dir());
        for (size_t i = 0; i < list.size() && i < 8; ++i) {
            const std::string when = format_time(std::time_t(list[i].modified));
            backups.rows.push_back(buttons("restore:" + std::to_string(i), when, {T("Restore", "Restaurer")}, list[i].name));
            backups.rows.back().confirm = true;
        }
        backups.note = card_tools::restore_scheduled(path)
                           ? T("A restore is waiting: the card is replaced at the next start.", "Une restauration est en attente : la carte sera remplacée au prochain démarrage.")
                           : list.empty() ? T("No copy yet: one is made at every start (Copies kept, above).", "Aucune copie : une est faite à chaque démarrage (Copies conservées, plus haut).")
                                          : T("A restore replaces the card at the next start; the card as it is now is copied first.",
                                              "Une restauration remplace la carte au prochain démarrage ; la carte actuelle est d'abord copiée.");
        out.push_back(std::move(backups));
        return out;
    }

    void card_event(const std::string& row) {
        const std::string path = card_image_path();
        std::string made, error;
        if (path.empty()) return;
        if (row == "export-card") {
            note_ = card_tools::export_card(path, export_dir(), made, error) ? T("Exported: ", "Exporté : ") + made : error;
        } else if (row.rfind("save:", 0) == 0) {
            note_ = card_tools::export_save(path, std::atoi(row.c_str() + 5), export_dir(), made, error) ? T("Exported: ", "Exporté : ") + made : error;
        } else if (row.rfind("restore:", 0) == 0) {
            const auto list = card_tools::list_backups(backup_dir());
            const size_t i = size_t(std::atoi(row.c_str() + 8));
            if (i < list.size())
                note_ = card_tools::schedule_restore(list[i].path, path, error) ? T("The card is restored at the next start.", "La carte sera restaurée au prochain démarrage.") : error;
        }
    }

    // ---- cheats ----------------------------------------------------------------------------------------------------
    std::vector<ov::HostSection> cheats_page() {
        std::vector<ov::HostSection> out;
        const std::vector<features::Cheat> cheats = features::cheats();
        const std::string id = features::game_id();
        ov::HostSection codes;
        codes.title = T("Codes for this game", "Codes de ce jeu");
        for (const features::Cheat& c : cheats) {
            Row r;
            r.kind = Kind::Toggle;
            r.id = "cheat:" + c.name;
            r.label = c.name;
            r.on = c.enabled;
            r.enabled = c.supported;
            r.help = c.builtin && c.supported ? (T("Built in", "Intégré") + (c.note.empty() ? std::string() : " · " + c.note)) : !c.supported ? (c.bad_type.empty() ? T("Not supported: the code is cut short", "Non pris en charge : le code est tronqué")
                                                       : T("Not supported: code type ", "Non pris en charge : type de code ") + c.bad_type) : c.author.empty() ? c.note : (c.note.empty() ? c.author : c.author + " · " + c.note);
            codes.rows.push_back(std::move(r));
        }
        if (codes.rows.empty()) {
            codes.note = id.empty() ? T("The game has not started yet.", "Le jeu n'a pas encore démarré.") : T("No code for this game yet: add one below.", "Aucun code pour ce jeu : ajoutez-en un ci-dessous.");
        } else {
            codes.note = T("Codes are applied once per frame while they are on.", "Les codes sont appliqués à chaque image tant qu'ils sont activés.");
        }
        out.push_back(std::move(codes));

        ov::HostSection add;
        add.title = T("Add a code", "Ajouter un code");
        auto field = [&](const char* row_id, std::string label, std::string help, const std::string& value, std::string hint) {
            Row r;
            r.kind = Kind::Text;
            r.id = row_id, r.label = std::move(label), r.help = std::move(help), r.value = value, r.hint = std::move(hint);
            r.enabled = !id.empty();
            return r;
        };
        add.rows.push_back(field("new-name", T("Name", "Nom"), T("What the code is called in the list.", "Le nom du code dans la liste."), new_name_, "Infinite HP"));
        add.rows.push_back(field("new-code", T("Code", "Code"),
                                 T("Gecko lines (pairs of 8 hex digits, as in 04123456 0000270F). Paste them all on one line.", "Lignes Gecko (paires de 8 chiffres hexa, comme 04123456 0000270F). Collez-les sur une seule ligne."), new_code_, "04123456 0000270F"));
        Row go = buttons("add", T("Add to the list", "Ajouter à la liste"), {T("Add", "Ajouter")});
        go.enabled = !id.empty();
        add.rows.push_back(std::move(go));
        if (!note_.empty()) add.rows.push_back(info("last", T("Last action", "Dernière action"), note_));
        out.push_back(std::move(add));

        if (std::any_of(cheats.begin(), cheats.end(), [](const features::Cheat& c) { return !c.builtin; })) {
            ov::HostSection del;
            del.title = T("Delete a code", "Supprimer un code");
            for (const features::Cheat& c : cheats) {
                if (c.builtin) continue;  // the game's own codes are not the player's to delete
                Row r = buttons("delete:" + c.name, c.name, {T("Delete", "Supprimer")});
                r.confirm = true;  // the button turns red and asks again
                del.rows.push_back(std::move(r));
            }
            out.push_back(std::move(del));
        }

        ov::HostSection where;
        where.title = T("Folder", "Dossier");
        where.rows.push_back(folder_row("cheats", T("Cheats folder", "Dossier des codes"), id.empty() ? std::string() : id + ".ini"));
        where.note = T("The INI files are in Dolphin's format: a game's file can be copied here as it is.", "Les fichiers INI sont au format Dolphin : le fichier d'un jeu se copie ici tel quel.");
        out.push_back(std::move(where));
        return out;
    }

    void add_cheat() {
        std::string error;
        if (features::add_cheat(new_name_, new_code_, error)) {
            note_ = T("Added: ", "Ajouté : ") + new_name_;
            new_name_.clear();
            new_code_.clear();
        } else {
            note_ = error;
        }
    }

    void delete_cheat(const std::string& name) {
        set_cheat(name, false);
        std::string error;
        note_ = features::remove_cheat(name, error) ? T("Deleted: ", "Supprimé : ") + name : error;
    }

    void set_cheat(const std::string& name, bool on) {
        if (!overlay) return;
        std::vector<std::string> names = gecko_names();
        names.erase(std::remove(names.begin(), names.end(), name), names.end());
        if (on) names.push_back(name);
        std::string joined;
        for (const std::string& n : names) joined += (joined.empty() ? "" : "|") + n;
        std::string error;
        if (overlay->instance().set_raw("main", "cheats/enabled", toml_quote(joined), error)) store_.reload();
        else note_ = error;
    }

    std::vector<std::string> gecko_names() const {
        std::vector<std::string> out;
        const std::string joined = store_.values().cheats.enabled;
        for (size_t from = 0; from <= joined.size();) {
            size_t to = joined.find('|', from);
            if (to == std::string::npos) to = joined.size();
            if (to > from) out.push_back(joined.substr(from, to - from));
            from = to + 1;
        }
        return out;
    }

    // ---- help ------------------------------------------------------------------------------------------------------
    std::vector<ov::HostSection> help_page() {
        ov::HostSection about;
        about.title = T("About and play time", "À propos et temps de jeu");
        about.rows.push_back(info("time", T("Play time", "Temps de jeu"), format_duration(features::play_seconds())));
        about.rows.push_back(info("data", T("Data folder", "Dossier de données"), store_.data_dir().empty() ? "-" : store_.data_dir()));
        const std::string id = features::game_id();
        if (!id.empty()) about.rows.push_back(info("id", T("Game id", "Identifiant du jeu"), id));
        ov::HostSection report;
        report.title = T("Bug report", "Rapport de bug");
        report.rows.push_back(buttons("bug", T("Diagnostic bundle", "Rapport de diagnostic"), {T("Create", "Créer")},
                                      T("Records the next frame with the state of the renderer, like F10.", "Enregistre la prochaine image et l'état du moteur de rendu, comme F10.")));
        if (!note_.empty()) report.rows.push_back(info("last", T("Last action", "Dernière action"), note_));
        return {about, report};
    }

    settings::Store& store_;
    std::string note_;
    std::string new_name_, new_code_;  // the "Add a code" fields, kept until the code is added
    std::chrono::steady_clock::time_point last_play_write_ = std::chrono::steady_clock::now();
};

std::unique_ptr<GameCubeHost> g_host;
std::unique_ptr<ov::Overlay> g_overlay;

}  // namespace

bool start(SDL_Window* window, settings::Store& store, const std::string& manifest) {
    std::string path = manifest;
    if (path.empty())
        if (const char* env = std::getenv("TOREC_MANIFEST")) path = env;
    if (path.empty()) {
        std::fprintf(stderr, "[overlay] no manifest (TOREC_MANIFEST): the settings overlay is off\n");
        return false;
    }
    g_host = std::make_unique<GameCubeHost>(store);
    ov::Options options;
    options.manifest_path = path;
    options.paths.data = store.data_dir();
    options.paths.install = std::filesystem::path(path).parent_path().string();
    options.host = g_host.get();
    std::string error;
    g_overlay = ov::Overlay::create(window, options, error);
    if (!g_overlay) {
        std::fprintf(stderr, "[overlay] %s: the settings overlay is off\n", error.c_str());
        g_host.reset();
        return false;
    }
    g_host->overlay = g_overlay.get();
    return true;
}

void stop() {
    if (g_host) g_host->overlay = nullptr;
    g_overlay.reset();
    g_host.reset();
}

bool process_event(const SDL_Event& event) { return g_overlay && g_overlay->process_event(event); }
void draw(int window_w, int window_h, double game_fps) {
    if (!g_overlay) return;
    g_host->tick();
    g_overlay->draw(window_w, window_h, game_fps);
}
bool visible() { return g_overlay && g_overlay->visible(); }
bool quit_requested() { return g_host && g_host->quit_ || (g_overlay && g_overlay->quit_requested()); }

}  // namespace gcrecomp::gp::overlay_glue
