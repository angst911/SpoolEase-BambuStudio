#include "SpoolEaseFilamentLink.hpp"

#include "SpoolEaseBackup.hpp"
#include "SpoolEaseConfig.hpp"
#include "SpoolEaseInventory.hpp"
#include "SpoolEaseLog.hpp"

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/fila_manager/wgtFilaManagerCloudDispatcher.h"
#include "slic3r/GUI/fila_manager/wgtFilaManagerColorType.h"
#include "slic3r/GUI/fila_manager/wgtFilaManagerStore.h"
#include "slic3r/GUI/EncodedFilament.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <nlohmann/json.hpp>

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/timer.h>
#include <wx/choice.h>
#include <wx/dialog.h>
#include <wx/msgdlg.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <set>
#include <thread>
#include <vector>

namespace Slic3r { namespace SpoolEase {

namespace {

// The SpoolEase id in a Filament Manager note ("SpoolEase #123"), or "". A plain scan, not a
// regex: this runs for every tray on every printer update.
std::string marked_id(const std::string& note)
{
    static const std::string key = "SpoolEase #";
    for (size_t pos = note.find(key); pos != std::string::npos; pos = note.find(key, pos + 1)) {
        if (pos > 0 && std::isalnum(static_cast<unsigned char>(note[pos - 1])))
            continue;
        size_t end = pos + key.size();
        while (end < note.size() && std::isdigit(static_cast<unsigned char>(note[end])))
            ++end;
        if (end == pos + key.size() || (end < note.size() && std::isalnum(static_cast<unsigned char>(note[end]))))
            continue;
        return note.substr(pos + key.size(), end - pos - key.size());
    }
    return std::string();
}

std::string mark_for(const std::string& spool_id)
{
    return "SpoolEase #" + spool_id;
}

// Brand, material and colour names as SpoolEase and the Filament Manager write them differ in small
// ways ("Bambu" / "Bambu Lab", "Sunlu" / "SUNLU", "Light Gray" / "Light Grey"); compare a plain form.
std::string plain_name(const std::string& text)
{
    std::string out;
    for (unsigned char c : text)
        if (std::isalnum(c))
            out.push_back(char(std::tolower(c)));
    return out;
}

std::string plain_brand(const std::string& brand)
{
    std::string b = plain_name(brand);
    for (const char* tail : {"lab", "labs", "3d", "filament", "filaments"}) {
        const std::string t = tail;
        if (b.size() > t.size() + 2 && b.compare(b.size() - t.size(), t.size(), t) == 0)
            b.erase(b.size() - t.size());
    }
    return b;
}

std::string plain_colour(const std::string& colour)
{
    std::string text = colour;
    if (const size_t open = text.rfind('('); open != std::string::npos && text.find(')', open) != std::string::npos) {
        bool code = true; // Bambu colour codes: "Cocoa Brown (10802)"
        for (size_t i = open + 1; i < text.find(')', open); ++i)
            code = code && std::isdigit(static_cast<unsigned char>(text[i]));
        if (code)
            text.erase(open);
    }
    std::string c = plain_name(text);
    for (size_t pos = c.find("grey"); pos != std::string::npos; pos = c.find("grey", pos))
        c.replace(pos, 4, "gray");
    return c;
}

// The words of a name, lower case, split at anything that is not a letter or digit.
std::vector<std::string> words(const std::string& text)
{
    std::vector<std::string> out(1);
    for (unsigned char c : text) {
        if (std::isalnum(c))
            out.back().push_back(char(std::tolower(c)));
        else if (!out.back().empty())
            out.emplace_back();
    }
    if (out.back().empty())
        out.pop_back();
    return out;
}

// Same material family. The Filament Manager often stores the series in its material field
// ("PLA Basic", "PLA+ 2.0", "SUNLU PLA+ 2.0") where SpoolEase says "PLA", so the family matches
// when either name, read as words, contains the other's first word ("plus" counts as "+").
bool same_material(const std::string& a, const std::string& b)
{
    const auto wa = words(a), wb = words(b);
    if (wa.empty() || wb.empty())
        return wa.empty() && wb.empty();
    auto has = [](const std::vector<std::string>& ws, const std::string& w) {
        return std::find(ws.begin(), ws.end(), w) != ws.end();
    };
    return has(wb, wa.front()) || has(wa, wb.front());
}

enum class Likeness { Other, Near, Same };

// How closely a Filament Manager spool matches the SpoolEase spool: Same when brand, material and
// colour agree (where both give them), Near when only the material does, Other otherwise.
Likeness likeness(const SlotInventory& inv, const GUI::FilamentSpool& sp)
{
    if (!same_material(inv.material_type, sp.material_type))
        return Likeness::Other;
    const bool brand_ok  = inv.brand.empty() || sp.brand.empty() || plain_brand(inv.brand) == plain_brand(sp.brand);
    const bool colour_ok = inv.color_name.empty() || sp.color_name.empty() || plain_colour(inv.color_name) == plain_colour(sp.color_name);
    return brand_ok && colour_ok ? Likeness::Same : Likeness::Near;
}

bool looks_alike(const SlotInventory& inv, const GUI::FilamentSpool& sp)
{
    return sp.status != "archived" && likeness(inv, sp) == Likeness::Same;
}

const GUI::FilamentSpool* find_marked(const GUI::wgtFilaManagerStore& store, const std::string& spool_id)
{
    const GUI::FilamentSpool* found = nullptr;
    for (const auto& id : store.all_spool_ids()) {
        const GUI::FilamentSpool* sp = store.get_spool(id);
        if (sp && marked_id(sp->note) == spool_id) {
            if (found)
                return nullptr; // two spools claim the same SpoolEase spool: trust neither
            found = sp;
        }
    }
    return found;
}

bool write_mark(const GUI::FilamentSpool& sp, const std::string& spool_id, const char* why)
{
    auto* disp = GUI::wxGetApp().fila_manager_cloud_disp();
    if (!disp)
        return false;
    std::string note = sp.note;
    while (!note.empty() && std::isspace(static_cast<unsigned char>(note.back())))
        note.pop_back();
    note += (note.empty() ? "" : " ") + mark_for(spool_id);
    nlohmann::json patch = {{"note", note}};
    disp->enqueue_push_update(sp.spool_id, patch);
    SPOOLEASE_LOG(info) << "SpoolEase: linked Filament Manager spool " << sp.spool_id << " to SpoolEase #" << spool_id << " (" << why << ")";
    return true;
}

struct LoadedSlot
{
    std::string   dev_id;
    std::string   dev_name;
    std::string   ams_id;
    std::string   slot_id;
    std::string   label;
    std::string   tray_tag; // spool uuid the AMS reports, when valid
    SlotInventory inv; // spool_id empty: SpoolEase has no spool for this tray
};

std::string slot_label(const std::string& ams_id, const std::string& slot_id)
{
    int ams = -1, slot = 0;
    try {
        ams  = std::stoi(ams_id);
        slot = std::stoi(slot_id);
    } catch (...) {
        return ams_id + "/" + slot_id;
    }
    if (ams == VIRTUAL_TRAY_MAIN_ID)
        return "Ext";
    if (ams == VIRTUAL_TRAY_DEPUTY_ID)
        return "Ext-L";
    if (ams >= 128)
        return std::string("HT-") + char('A' + ams - 128);
    return std::string(1, char('A' + ams)) + std::to_string(slot + 1);
}

// Every loaded tray of the printer, with SpoolEase's spool where it has one.
std::vector<LoadedSlot> loaded_slots(MachineObject* obj)
{
    std::vector<LoadedSlot> out;
    if (!obj)
        return out;
    auto fila = obj->GetFilaSystem();
    if (!fila)
        return out;

    auto consider = [&](const DevAmsTray& tray) {
        if (!tray.is_exists)
            return;
        const DevAmsSlotId id = tray.get_ams_slot_id();
        LoadedSlot s;
        s.dev_id   = obj->get_dev_id();
        s.dev_name = obj->get_dev_name();
        s.ams_id   = std::to_string(id.first);
        s.slot_id  = std::to_string(id.second);
        s.label    = slot_label(s.ams_id, s.slot_id);
        if (tray.is_bbl && GUI::FilamentSpool::is_valid_tag_uid(tray.uuid))
            s.tray_tag = tray.uuid;
        if (const auto inv = slot_inventory(s.dev_id, s.ams_id, s.slot_id))
            s.inv = *inv;
        out.push_back(s);
    };
    for (auto& [ams_id, ams] : fila->GetAmsList()) {
        if (!ams)
            continue;
        for (auto& [slot_id, tray] : ams->GetTrays())
            if (tray)
                consider(*tray);
    }
    for (const auto& [vt_id, vt_tray] : fila->GetVirtualTrays())
        consider(vt_tray);
    return out;
}

std::map<std::string, std::chrono::steady_clock::time_point> s_last_learn;
std::set<std::string> s_learned; // Filament Manager spool ids marked this session
std::map<std::string, std::string> s_last_reason; // per tray: the last link reason logged

// LAN-mode auto-add state, per Bambu spool uuid.
struct AddState
{
    std::string                           slot;       // dev/ams/slot where it was last seen
    std::chrono::steady_clock::time_point since;      // seen there, unchanged, since then
    std::chrono::steady_clock::time_point last_try{}; // last create sent
    int                                   tries{0};
};
std::map<std::string, AddState> s_add;
std::set<std::string>           s_seen_in_store; // tags the Filament Manager held this session

bool tag_differs(const std::string& tray_tag, const GUI::FilamentSpool& sp)
{
    return GUI::FilamentSpool::is_valid_tag_uid(tray_tag) && GUI::FilamentSpool::is_valid_tag_uid(sp.tag_uid) && sp.tag_uid != tray_tag;
}

} // namespace

const GUI::FilamentSpool* linked_fila_spool(const GUI::wgtFilaManagerStore& store,
                                            const std::string&              dev_id,
                                            const std::string&              ams_id,
                                            const std::string&              slot_id)
{
    const auto inv = slot_inventory(dev_id, ams_id, slot_id);
    if (!inv || inv->spool_id.empty())
        return nullptr;
    return find_marked(store, inv->spool_id);
}

void learn_fila_links(MachineObject* obj)
{
    if (!obj)
        return;
    auto* store = GUI::wxGetApp().fila_manager_store();
    if (!store || !GUI::wxGetApp().fila_manager_cloud_disp())
        return;

    const std::string dev_id = obj->get_dev_id();
    const auto        now    = std::chrono::steady_clock::now();
    auto&             last   = s_last_learn[dev_id];
    if (now - last < std::chrono::seconds(5))
        return;
    last = now;

    auto fila = obj->GetFilaSystem();
    if (!fila)
        return;

    // Why each tray was or wasn't linked, logged when it changes. Never logs the tag itself.
    auto report = [&](const DevAmsTray& tray, const std::string& why) {
        const DevAmsSlotId id  = tray.get_ams_slot_id();
        std::string&       old = s_last_reason[dev_id + "/" + std::to_string(id.first) + "/" + std::to_string(id.second)];
        if (old != why) {
            old = why;
            SPOOLEASE_LOG(info) << "SpoolEase: Filament Manager link, tray " << slot_label(std::to_string(id.first), std::to_string(id.second))
                                << ": " << why;
        }
    };
    auto consider = [&](const DevAmsTray& tray) {
        if (!tray.is_exists)
            return;
        const DevAmsSlotId id = tray.get_ams_slot_id();
        const auto inv = slot_inventory(dev_id, std::to_string(id.first), std::to_string(id.second));
        if (!inv || inv->spool_id.empty())
            return report(tray, "SpoolEase has no spool here");
        if (const auto* linked = find_marked(*store, inv->spool_id)) {
            if (tray.is_bbl && tag_differs(tray.uuid, *linked))
                return report(tray, "linked by note (SpoolEase #" + inv->spool_id + " -> " + linked->spool_id +
                                        "), but that Filament Manager spool's RFID tag is not the one in this tray; the note may be on the wrong spool");
            return report(tray, "linked by note (SpoolEase #" + inv->spool_id + " -> " + linked->spool_id + ")");
        }
        // A clean read: the tray is done reading and reports a Bambu spool by its tag.
        if (!tray.is_bbl)
            return report(tray, "SpoolEase #" + inv->spool_id + " not linked; the AMS reports no Bambu tag");
        if (tray.is_reading(obj))
            return report(tray, "SpoolEase #" + inv->spool_id + " not linked; the AMS is reading");
        if (!GUI::FilamentSpool::is_valid_tag_uid(tray.uuid))
            return report(tray, "SpoolEase #" + inv->spool_id + " not linked; the AMS gives no spool uuid");
        const GUI::FilamentSpool* tagged = store->find_by_tag_uid(tray.uuid);
        if (!tagged)
            return report(tray, "SpoolEase #" + inv->spool_id + " not linked; no Filament Manager spool has this tray's tag");
        if (s_learned.count(tagged->spool_id))
            return;
        if (!marked_id(tagged->note).empty())
            return report(tray, "the Filament Manager spool with this tag is linked to SpoolEase #" + marked_id(tagged->note));
        // The AMS 2 Pro shares one reader between slots and can report a neighbour's tag; only
        // learn when SpoolEase's record of the slot is the same filament as the tag says.
        if (!looks_alike(*inv, *tagged) || plain_brand(inv->brand) != "bambu" || !same_material(tray.m_fila_type, tagged->material_type))
            return report(tray, "SpoolEase #" + inv->spool_id + " not linked; the tagged Filament Manager spool " + tagged->spool_id +
                                    " does not look like it");
        if (write_mark(*tagged, inv->spool_id, "Bambu tag read in the AMS"))
            s_learned.insert(tagged->spool_id);
    };
    for (auto& [ams_id, ams] : fila->GetAmsList()) {
        if (!ams)
            continue;
        for (auto& [slot_id, tray] : ams->GetTrays())
            if (tray)
                consider(*tray);
    }
    for (const auto& [vt_id, vt_tray] : fila->GetVirtualTrays())
        consider(vt_tray);
}

void show_fila_link_dialog(wxWindow& parent)
{
    auto* store = GUI::wxGetApp().fila_manager_store();
    auto* disp  = GUI::wxGetApp().fila_manager_cloud_disp();
    if (!store || !disp) {
        wxMessageBox("The Filament Manager is not available (it may be turned off, or you are not signed in).", "SpoolEase", wxOK | wxICON_INFORMATION, &parent);
        return;
    }
    DeviceManager* dev = GUI::wxGetApp().getDeviceManager();
    MachineObject* obj = dev ? dev->get_selected_machine() : nullptr;
    if (!obj) {
        wxMessageBox("Select a printer first.", "SpoolEase", wxOK | wxICON_INFORMATION, &parent);
        return;
    }

    struct Row
    {
        LoadedSlot                       slot;
        std::string                      tray_tag; // the tray's spool uuid, when the AMS reports one
        std::vector<std::string>         candidates; // Filament Manager spool ids: look-alikes, same material, the rest
        size_t                           exact{0};
        size_t                           same_material_end{0};
        wxChoice*                        choice{nullptr};
    };
    std::vector<Row> rows;
    std::set<std::string> taken; // Filament Manager spools already linked to a SpoolEase spool
    for (const auto& id : store->all_spool_ids())
        if (const auto* sp = store->get_spool(id); sp && !marked_id(sp->note).empty())
            taken.insert(id);

    int linked = 0;
    std::vector<std::string> unknown; // loaded trays SpoolEase has no spool for
    for (const auto& s : loaded_slots(obj)) {
        if (s.inv.spool_id.empty()) {
            unknown.push_back(s.label);
            continue;
        }
        if (find_marked(*store, s.inv.spool_id)) {
            ++linked;
            continue;
        }
        Row r;
        r.slot     = s;
        r.tray_tag = s.tray_tag;
        // Every unlinked, unarchived spool is offered; the likeliest come first. The user decides.
        std::vector<std::string> near_ids, other;
        for (const auto& id : store->all_spool_ids()) {
            const auto* sp = store->get_spool(id);
            if (!sp || taken.count(id) || sp->status == "archived")
                continue;
            const Likeness l = likeness(s.inv, *sp);
            (l == Likeness::Same ? r.candidates : l == Likeness::Near ? near_ids : other).push_back(id);
        }
        r.exact = r.candidates.size();
        r.candidates.insert(r.candidates.end(), near_ids.begin(), near_ids.end());
        r.same_material_end = r.candidates.size();
        r.candidates.insert(r.candidates.end(), other.begin(), other.end());
        rows.push_back(r);
    }

    std::string unknown_text;
    for (const auto& u : unknown)
        unknown_text += (unknown_text.empty() ? "" : ", ") + u;
    if (!unknown_text.empty())
        unknown_text = "SpoolEase has no spool for " + unknown_text + ", so those trays can't be linked here. "
                       "Assign a spool to them in SpoolEase first.";

    if (rows.empty()) {
        wxMessageBox(wxString::Format("All %d SpoolEase spools loaded in %s are linked to the Filament Manager.", linked,
                                      wxString::FromUTF8(obj->get_dev_name())) +
                         (unknown_text.empty() ? wxString() : "\n\n" + wxString::FromUTF8(unknown_text)),
                     "SpoolEase", wxOK | wxICON_INFORMATION, &parent);
        return;
    }

    wxDialog dlg(&parent, wxID_ANY, "Link SpoolEase spools to the Filament Manager", wxDefaultPosition, wxDefaultSize,
                 wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
    auto* top = new wxBoxSizer(wxVERTICAL);
    auto* intro = new wxStaticText(&dlg, wxID_ANY,
        "These spools are loaded and known to SpoolEase, but no Filament Manager spool is linked to them. "
        "Pick the matching Filament Manager spool to link it; the link is the text \"SpoolEase #id\" "
        "added to that spool's note. Nothing is written for rows left on \"Don't link\".");
    intro->Wrap(dlg.FromDIP(560));
    top->Add(intro, 0, wxALL, dlg.FromDIP(10));
    if (!unknown_text.empty()) {
        auto* missing = new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8(unknown_text));
        missing->Wrap(dlg.FromDIP(560));
        top->Add(missing, 0, wxLEFT | wxRIGHT | wxBOTTOM, dlg.FromDIP(10));
    }

    auto* scroll = new wxScrolledWindow(&dlg, wxID_ANY);
    scroll->SetScrollRate(0, dlg.FromDIP(10));
    auto* grid = new wxFlexGridSizer(2, dlg.FromDIP(6), dlg.FromDIP(10));
    grid->AddGrowableCol(1, 1);
    for (auto& r : rows) {
        const std::string who = r.slot.label + "  #" + display_spool_id(r.slot.inv.spool_id) + "  " + display_spool_details(r.slot.inv);
        grid->Add(new wxStaticText(scroll, wxID_ANY, wxString::FromUTF8(who)), 0, wxALIGN_CENTER_VERTICAL);
        wxArrayString items;
        items.Add(r.candidates.empty() ? "No unlinked spool in the Filament Manager" : "Don't link");
        for (size_t ci = 0; ci < r.candidates.size(); ++ci) {
            const auto* sp = store->get_spool(r.candidates[ci]);
            std::string text = std::string(ci < r.exact ? "" : ci < r.same_material_end ? "(other brand/colour) " : "(other material) ") + sp->brand + " " + sp->material_type + (sp->series.empty() ? "" : " " + sp->series) + " " + sp->color_name;
            char buf[48];
            std::snprintf(buf, sizeof(buf), "  (%.0f g left)", sp->net_weight);
            text += buf;
            if (r.slot.inv.weight_net && sp->net_weight > 0 && std::abs(*r.slot.inv.weight_net - sp->net_weight) > 150) {
                char w[64];
                std::snprintf(w, sizeof(w), "  [SpoolEase says %.0f g]", *r.slot.inv.weight_net);
                text += w;
            }
            if (tag_differs(r.tray_tag, *sp))
                text += "  [RFID tag differs from the spool in the tray]";
            if (!sp->note.empty())
                text += "  note: " + sp->note.substr(0, 40);
            items.Add(wxString::FromUTF8(text));
        }
        r.choice = new wxChoice(scroll, wxID_ANY, wxDefaultPosition, wxDefaultSize, items);
        r.choice->SetSelection(0);
        r.choice->Enable(!r.candidates.empty());
        grid->Add(r.choice, 1, wxEXPAND);
    }
    scroll->SetSizer(grid);
    scroll->FitInside();
    scroll->SetMinSize(wxSize(dlg.FromDIP(720), std::min(dlg.FromDIP(420), grid->CalcMin().y + dlg.FromDIP(10))));
    top->Add(scroll, 1, wxEXPAND | wxLEFT | wxRIGHT, dlg.FromDIP(10));
    top->Add(dlg.CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, dlg.FromDIP(10));
    if (auto* ok = dynamic_cast<wxButton*>(dlg.FindWindow(wxID_OK)))
        ok->SetLabel("Link selected");
    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();

    if (dlg.ShowModal() != wxID_OK)
        return;

    // A Filament Manager spool whose RFID tag is not the one in the tray is most likely another
    // spool of the same filament (an empty one, say); ask before linking it.
    std::string differing;
    for (const auto& r : rows) {
        const int sel = r.choice ? r.choice->GetSelection() : 0;
        if (sel > 0 && sel <= int(r.candidates.size()))
            if (const auto* sp = store->get_spool(r.candidates[sel - 1]); sp && tag_differs(r.tray_tag, *sp))
                differing += (differing.empty() ? "" : ", ") + r.slot.label;
    }
    if (!differing.empty() &&
        wxMessageBox(wxString::FromUTF8("The Filament Manager spool picked for " + differing +
                                        " has a different RFID tag from the spool the AMS reads in that tray, so it may be another "
                                        "spool of the same filament. Link anyway?"),
                     "SpoolEase", wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, &parent) != wxYES)
        return;

    std::set<std::string> used;
    int written = 0;
    for (const auto& r : rows) {
        const int sel = r.choice ? r.choice->GetSelection() : 0;
        if (sel <= 0 || sel > int(r.candidates.size()))
            continue;
        const std::string& id = r.candidates[sel - 1];
        if (!used.insert(id).second) {
            SPOOLEASE_LOG(warning) << "SpoolEase: Filament Manager spool " << id << " picked twice; linked only once";
            continue;
        }
        if (const auto* sp = store->get_spool(id); sp && write_mark(*sp, r.slot.inv.spool_id, "confirmed by the user"))
            ++written;
    }
    if (written)
        wxMessageBox(wxString::Format("%d link%s sent to the Bambu cloud. The Filament Manager shows them once the cloud accepts them.",
                                      written, written == 1 ? "" : "s"),
                     "SpoolEase", wxOK | wxICON_INFORMATION, &parent);
}

bool auto_add_enabled()
{
    auto* cfg = GUI::wxGetApp().app_config;
    return !cfg || cfg->get("spoolease_fm_auto_add") != "0";
}

void set_auto_add_enabled(bool on)
{
    if (auto* cfg = GUI::wxGetApp().app_config)
        cfg->set("spoolease_fm_auto_add", on ? "1" : "0");
}

void auto_add_lan_rfid_spools(MachineObject* obj)
{
    using clock = std::chrono::steady_clock;
    if (!obj || !auto_add_enabled())
        return;
    auto* store = GUI::wxGetApp().fila_manager_store();
    auto* disp  = GUI::wxGetApp().fila_manager_cloud_disp();
    if (!store || !disp || disp->last_synced_at().empty() || disp->is_pulling())
        return; // wait for a completed pull, so the store is the cloud's current list
    auto fila = obj->GetFilaSystem();
    if (!fila)
        return;

    for (const auto& id : store->all_spool_ids())
        if (const auto* sp = store->get_spool(id); sp && GUI::FilamentSpool::is_valid_tag_uid(sp->tag_uid))
            s_seen_in_store.insert(sp->tag_uid);

    const std::string dev_id = obj->get_dev_id();
    const auto        now    = clock::now();

    // Bambu spools the AMS reports cleanly now, by uuid; a uuid in two slots is a shared-reader echo.
    struct Seen
    {
        const DevAmsTray* tray;
        std::string       ams_id, slot_id;
        int               ams_type;
    };
    std::map<std::string, std::vector<Seen>> seen;
    for (auto& [ams_id, ams] : fila->GetAmsList()) {
        if (!ams || !ams->IsExist() || ams->GetAmsType() == DevAmsType::AMS_LITE)
            continue;
        for (auto& [slot_id, tray] : ams->GetTrays()) {
            if (!tray || !tray->is_exists || tray->is_reading(obj) || !tray->is_tray_info_ready())
                continue;
            if (tray->tag_uid.size() != 16 || tray->tag_uid.substr(12, 2) != "01" || !GUI::FilamentSpool::is_valid_tag_uid(tray->uuid))
                continue; // not a Bambu RFID spool
            seen[tray->uuid].push_back({tray, ams_id, slot_id, static_cast<int>(ams->GetAmsType())});
        }
    }

    for (auto& [uuid, where] : seen) {
        const std::string label = slot_label(where.front().ams_id, where.front().slot_id);
        if (store->find_by_tag_uid(uuid)) { // archived spools count too: the store keeps them
            s_add.erase(uuid);
            continue;
        }
        if (where.size() > 1) {
            SPOOLEASE_LOG(info) << "SpoolEase: auto-add skipped for tray " << label << ": the same tag shows in another slot";
            continue;
        }
        if (s_seen_in_store.count(uuid))
            continue; // it was in the Filament Manager this session and is gone now: deleted by the user
        const Seen&       w        = where.front();
        const std::string slot_key = dev_id + "/" + w.ams_id + "/" + w.slot_id;
        AddState&         st       = s_add[uuid];
        if (st.slot != slot_key) {
            st.slot  = slot_key;
            st.since = now;
            continue;
        }
        if (now - st.since < std::chrono::seconds(15))
            continue; // must read the same in the same slot for a while
        if (st.tries >= 3 || (st.tries > 0 && now - st.last_try < std::chrono::minutes(5)))
            continue; // a create is in flight or failed; retry later, a few times at most

        const DevAmsTray& tray = *w.tray;
        const auto        inv  = slot_inventory(dev_id, w.ams_id, w.slot_id);
        if (inv && !inv->spool_id.empty() && !inv->material_type.empty() && !same_material(inv->material_type, tray.m_fila_type)) {
            if (st.tries == 0) {
                SPOOLEASE_LOG(info) << "SpoolEase: auto-add skipped for tray " << label << ": SpoolEase has " << inv->material_type
                                    << " there, the tag says " << tray.m_fila_type;
                st.tries = 3;
            }
            continue;
        }

        if (inv && !inv->spool_id.empty() && inventory_sync_enabled())
            continue; // the SpoolEase inventory sync adds this spool, with its RFID

        // SpoolEase's spool here already has a Filament Manager entry (linked by note, perhaps created
        // without an RFID by the OrcaSlicer plugin): never add a second one.
        if (inv && !inv->spool_id.empty()) {
            if (const auto* linked = find_marked(*store, inv->spool_id)) {
                if (st.tries == 0) {
                    const bool other_tag = GUI::FilamentSpool::is_valid_tag_uid(linked->tag_uid);
                    SPOOLEASE_LOG(info) << "SpoolEase: auto-add skipped for tray " << label << ": SpoolEase #" << inv->spool_id
                                        << " is linked to Filament Manager spool " << linked->spool_id
                                        << (other_tag ? ", whose RFID tag is another spool's; the note may be on the wrong spool"
                                                      : ", which has no RFID tag");
                    st.tries = 3;
                }
                continue;
            }
        }

        GUI::FilamentSpool sp;
        sp.tag_uid      = uuid;
        sp.filament_id  = tray.setting_id;
        sp.tray_id_name = tray.tray_id_name;
        sp.material_type = tray.m_fila_type;
        sp.series       = tray.sub_brands;
        if (auto* bundle = GUI::wxGetApp().preset_bundle)
            if (auto info = bundle->get_filament_by_filament_id(tray.setting_id))
                sp.brand = info->vendor;
        if (sp.brand.empty())
            sp.brand = "Bambu Lab";
        auto hex = [](std::string c) {
            if (c.empty())
                return c;
            if (c[0] != '#')
                c = "#" + c;
            return c.substr(0, 9);
        };
        std::vector<std::string> cols = tray.cols.empty() ? std::vector<std::string>{tray.color} : tray.cols;
        for (const auto& c : cols)
            if (!c.empty())
                sp.colors.push_back(hex(c));
        sp.color_code = sp.colors.empty() ? std::string() : sp.colors.front();
        sp.color_type = GUI::from_ams_color_type(tray.ctype, sp.colors.size());
        if (sp.colors.size() <= 1)
            sp.colors.clear();
        if (auto* q = GUI::wxGetApp().get_filament_color_code_query(); q && !tray.setting_id.empty() && !sp.color_code.empty()) {
            std::vector<wxString> hx;
            for (const auto& c : cols)
                hx.emplace_back(wxString::FromUTF8(hex(c)));
            if (auto* ci = q->GetFilaInfo(wxString::FromUTF8(tray.setting_id), hx, sp.color_type))
                sp.color_name = ci->GetFilaColorName().utf8_string();
        }
        try { sp.initial_weight = std::stoi(tray.weight); } catch (...) {}
        sp.net_weight = tray.get_filament_remain_weight().value_or(0);
        if (sp.initial_weight > 0 && sp.net_weight > 0)
            sp.remain_percent = int(sp.net_weight * 100.0 / sp.initial_weight + 0.5);
        sp.entry_method = "ams_sync";
        // Link it to SpoolEase's spool in the same step when SpoolEase holds the same kind of spool there.
        if (inv && !inv->spool_id.empty() && !find_marked(*store, inv->spool_id) && plain_brand(inv->brand) == "bambu" &&
            likeness(*inv, sp) == Likeness::Same)
            sp.note = mark_for(inv->spool_id);

        ++st.tries;
        st.last_try = now;
        SPOOLEASE_LOG(info) << "SpoolEase: adding the Bambu spool in tray " << label << " to the Filament Manager (LAN mode"
                            << (sp.note.empty() ? "" : ", linked to " + sp.note) << ", try " << st.tries << ")";
        disp->enqueue_push_create(sp);
    }
}

// ---------------------------------------------------------------------------------------------
// SpoolEase inventory -> Filament Manager. SpoolEase is the source: each spool it holds that is not
// empty gets one Filament Manager entry, identified by the "SpoolEase #id" note. Nothing is ever
// deleted, archived or changed here; look-alike entries without a note are never written
// automatically, only in the sync dialog.
// ---------------------------------------------------------------------------------------------
namespace {

struct StoreSpool
{
    std::string id, tag, type, subtype, color_name, color, brand, filament_id;
    int         total{1000};
    int         count{1};
    std::optional<int> gross, core;

    bool weighed() const { return gross && core; }
    int  net() const { return weighed() ? std::clamp(*gross - *core, 0, total) : total; }
    bool empty() const { return weighed() && *gross - *core <= 5; }
};

std::vector<std::string> csv_row(const std::string& line)
{
    std::vector<std::string> out(1);
    bool quoted = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quoted) {
            if (c == '"' && i + 1 < line.size() && line[i + 1] == '"')
                out.back().push_back('"'), ++i;
            else if (c == '"')
                quoted = false;
            else
                out.back().push_back(c);
        } else if (c == '"')
            quoted = true;
        else if (c == ',')
            out.emplace_back();
        else if (c != '\r')
            out.back().push_back(c);
    }
    return out;
}

std::optional<int> to_int(const std::string& s)
{
    try {
        size_t used = 0;
        const double v = std::stod(s, &used);
        return used ? std::optional<int>(int(std::lround(v))) : std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

std::string trim(std::string s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.pop_back();
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
        ++b;
    return s.substr(b);
}

// SPOOLS.DB from the console's store backup. Any doubt about the format fails the whole read:
// a partial inventory must never be taken for the whole one.
bool parse_inventory(const std::string& raw, std::vector<StoreSpool>& out, std::string& error)
{
    std::map<std::string, std::string> files;
    size_t pos = raw.find('\n');
    if (pos == std::string::npos) {
        error = "empty backup";
        return false;
    }
    ++pos;
    while (pos < raw.size()) {
        size_t end = raw.find('\n', pos);
        if (end == std::string::npos)
            end = raw.size();
        const std::string line = trim(raw.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty())
            continue;
        try {
            const auto head = nlohmann::json::parse(line);
            const std::string path = head.at("path").get<std::string>();
            const size_t len = head.at("length").get<size_t>();
            if (pos + len > raw.size()) {
                error = "the backup was cut short";
                return false;
            }
            files[path] = raw.substr(pos, len);
            pos += len;
        } catch (...) {
            error = "the backup format is not the expected one";
            return false;
        }
    }
    if (!files.count("/store/SPOOLS.DB") || !files.count("/store/SPOOLS.DBM")) {
        error = "the backup has no spool table";
        return false;
    }
    try {
        const auto meta = nlohmann::json::parse(files["/store/SPOOLS.DBM"]);
        const std::string version = meta.at("version").is_string() ? meta["version"].get<std::string>() : meta["version"].dump();
        if (version.substr(0, version.find('.')) != "1") {
            error = "spool table version " + version + " is not supported";
            return false;
        }
    } catch (...) {
        error = "the spool table has no version";
        return false;
    }
    std::istringstream in(files["/store/SPOOLS.DB"]);
    std::string line;
    while (std::getline(in, line)) {
        const auto row = csv_row(line);
        if (row.empty() || row[0].empty() || !std::all_of(row[0].begin(), row[0].end(), [](unsigned char c) { return std::isdigit(c); }))
            continue; // blank, or a deleted record
        if (row.size() < 25) {
            error = "spool " + row[0] + " has " + std::to_string(row.size()) + " fields, expected 25";
            return false;
        }
        StoreSpool sp;
        sp.id          = row[0];
        sp.tag         = trim(row[1]);
        sp.type        = trim(row[2]);
        sp.subtype     = trim(row[3]);
        sp.color_name  = trim(row[4]);
        sp.color       = trim(row[5].substr(0, row[5].find(';')));
        sp.brand       = trim(row[7]);
        sp.total       = to_int(row[8]).value_or(1000);
        if (sp.total <= 0)
            sp.total = 1000;
        sp.core        = to_int(row[9]);
        const auto fresh = to_int(row[10]);
        if (!sp.core && fresh)
            sp.core = *fresh - sp.total;
        sp.gross       = to_int(row[11]);
        sp.filament_id = trim(row[12]);
        sp.count       = std::max(1, to_int(row[23]).value_or(1));
        out.push_back(sp);
    }
    return true;
}

std::string hex_colour(std::string c)
{
    c = trim(c);
    if (!c.empty() && c[0] == '#')
        c.erase(0, 1);
    if ((c.size() != 6 && c.size() != 8) || !std::all_of(c.begin(), c.end(), [](unsigned char x) { return std::isxdigit(x); }))
        return {};
    std::string out = "#" + c.substr(0, 6);
    for (auto& x : out)
        x = char(std::toupper(static_cast<unsigned char>(x)));
    return out;
}

SlotInventory as_inventory(const StoreSpool& s)
{
    SlotInventory inv;
    inv.spool_id         = s.id;
    inv.brand            = s.brand;
    inv.material_type    = s.type;
    inv.material_subtype = s.subtype;
    inv.color_name       = s.color_name;
    inv.weight_net       = float(s.net());
    return inv;
}

int count_marked(const GUI::wgtFilaManagerStore& store, const std::string& spool_id)
{
    int n = 0;
    for (const auto& id : store.all_spool_ids())
        if (const auto* sp = store.get_spool(id); sp && marked_id(sp->note) == spool_id)
            ++n;
    return n;
}

// The RFID (spool uuid) of a Bambu spool SpoolEase says is loaded in the selected printer.
std::string loaded_tag(const std::string& spool_id)
{
    DeviceManager* dev = GUI::wxGetApp().getDeviceManager();
    MachineObject* obj = dev ? dev->get_selected_machine() : nullptr;
    if (!obj)
        return {};
    for (const auto& s : loaded_slots(obj))
        if (s.inv.spool_id == spool_id)
            return s.tray_tag;
    return {};
}

GUI::FilamentSpool entry_for(const StoreSpool& s)
{
    GUI::FilamentSpool sp;
    sp.filament_id   = s.filament_id;
    sp.material_type = s.type.empty() ? "PLA" : s.type;
    sp.brand         = s.brand.empty() ? "Generic" : s.brand;
    if (auto* bundle = GUI::wxGetApp().preset_bundle; bundle && !s.filament_id.empty())
        if (auto info = bundle->get_filament_by_filament_id(s.filament_id)) {
            if (!info->vendor.empty())
                sp.brand = info->vendor;
            if (!info->filament_name.empty())
                sp.series = info->filament_name;
        }
    if (sp.series.empty()) {
        std::string name = s.brand;
        for (const auto& part : {s.type, s.subtype})
            if (!part.empty())
                name += (name.empty() ? "" : " ") + part;
        sp.series = name;
    }
    sp.color_code     = hex_colour(s.color);
    if (sp.color_code.empty())
        sp.color_code = "#808080";
    sp.color_name     = s.color_name;
    sp.initial_weight = s.total;
    sp.net_weight     = s.net();
    sp.remain_percent = int(s.net() * 100.0 / s.total + 0.5);
    sp.entry_method   = "manual";
    sp.note           = mark_for(s.id);
    sp.tag_uid        = loaded_tag(s.id);
    return sp;
}

struct InvPlan
{
    std::vector<const StoreSpool*>                                        add;     // nothing like it in the Filament Manager
    std::vector<std::pair<const StoreSpool*, std::vector<std::string>>>   check;   // unmarked look-alikes exist
    std::vector<std::string>                                              twice;   // SpoolEase ids on two entries
    std::vector<const StoreSpool*>                                        deleted; // had an entry, the user deleted it
    int linked{0}, empty{0}, stock{0}, pending{0};
};

std::mutex                                s_inv_mutex;
std::vector<StoreSpool>                   s_inv;
std::string                               s_inv_error;
std::chrono::steady_clock::time_point     s_inv_time{};
bool                                      s_inv_loaded{false}, s_inv_fetching{false};
std::map<std::string, std::chrono::steady_clock::time_point> s_inv_pending; // id -> create sent
std::map<std::string, int>                s_inv_tries;
bool                                      s_inv_asked{false};   // first-run summary shown this session

std::set<std::string> split_ids(const std::string& csv)
{
    std::set<std::string> out;
    std::string cur;
    for (char c : csv + ",") {
        if (c == ',') {
            if (!cur.empty())
                out.insert(cur);
            cur.clear();
        } else if (std::isdigit(static_cast<unsigned char>(c)))
            cur.push_back(c);
    }
    return out;
}

std::string join_ids(const std::set<std::string>& ids)
{
    std::string out;
    for (const auto& id : ids)
        out += (out.empty() ? "" : ",") + id;
    return out;
}

// SpoolEase ids that have had a Filament Manager entry in this Bambu account: an id here without an
// entry now was deleted by the user, and is not added back. Kept in the app config per account, so
// it survives restarts and a different account starts clean.
std::string known_key()
{
    auto* agent = GUI::wxGetApp().getAgent();
    const std::string user = agent ? agent->get_user_id() : std::string();
    return user.empty() ? std::string() : "spoolease_fm_known_ids_" + plain_name(user);
}

std::set<std::string> known_ids()
{
    auto*             cfg = GUI::wxGetApp().app_config;
    const std::string key = known_key();
    return cfg && !key.empty() ? split_ids(cfg->get(key)) : std::set<std::string>{};
}

void save_known_ids(const std::set<std::string>& ids)
{
    const std::string key = known_key();
    if (auto* cfg = GUI::wxGetApp().app_config; cfg && !key.empty())
        cfg->set(key, join_ids(ids));
}

InvPlan make_inv_plan(const std::vector<StoreSpool>& inv, const GUI::wgtFilaManagerStore& store)
{
    InvPlan plan;
    std::set<std::string> known = known_ids();
    const size_t          known_before = known.size();
    // Only trust "missing means deleted" when the pull looks whole: most known ids still have their
    // entry. An empty or partial reply would otherwise make everything look deleted.
    size_t known_present = 0;
    for (const auto& id : known)
        if (count_marked(store, id) > 0)
            ++known_present;
    const bool trust_missing = known.empty() || known_present * 2 >= known.size();
    std::set<std::string> taken;
    for (const auto& id : store.all_spool_ids())
        if (const auto* sp = store.get_spool(id); sp && !marked_id(sp->note).empty())
            taken.insert(id);
    const auto now = std::chrono::steady_clock::now();
    for (const auto& s : inv) {
        const int marks = count_marked(store, s.id);
        if (marks > 0) {
            known.insert(s.id);
            s_inv_pending.erase(s.id);
            ++plan.linked;
            if (marks > 1)
                plan.twice.push_back(s.id);
            continue;
        }
        if (s.empty()) {
            ++plan.empty;
            continue;
        }
        if (!s.weighed()) {
            ++plan.stock; // stock SpoolEase has never weighed: not added (Matt, 2027-01-02)
            continue;
        }
        if (known.count(s.id)) {
            if (trust_missing)
                plan.deleted.push_back(&s);
            continue;
        }
        if (auto it = s_inv_pending.find(s.id); it != s_inv_pending.end() && now - it->second < std::chrono::minutes(10)) {
            ++plan.pending;
            continue;
        }
        const SlotInventory      si = as_inventory(s);
        std::vector<std::string> alike;
        for (const auto& id : store.all_spool_ids())
            if (const auto* sp = store.get_spool(id); sp && !taken.count(id) && looks_alike(si, *sp))
                alike.push_back(id);
        if (alike.empty())
            plan.add.push_back(&s);
        else
            plan.check.push_back({&s, alike});
    }
    if (known.size() != known_before)
        save_known_ids(known);
    return plan;
}

bool send_create(const StoreSpool& s)
{
    auto* disp = GUI::wxGetApp().fila_manager_cloud_disp();
    if (!disp)
        return false;
    if (++s_inv_tries[s.id] > 3)
        return false;
    s_inv_pending[s.id] = std::chrono::steady_clock::now();
    const GUI::FilamentSpool sp = entry_for(s);
    SPOOLEASE_LOG(info) << "SpoolEase: adding SpoolEase #" << s.id << " (" << sp.series << " " << sp.color_name
                        << ") to the Filament Manager" << (sp.tag_uid.empty() ? "" : ", with its RFID");
    disp->enqueue_push_create(sp);
    return true;
}

std::string spool_text(const StoreSpool& s)
{
    std::string t = "#" + s.id + "  " + s.brand + " " + s.type + (s.subtype.empty() ? "" : " " + s.subtype) + " " + s.color_name;
    t += "  (" + std::to_string(s.net()) + " g)";
    return t;
}

// The sync dialog: what will be added, and the look-alikes to decide. Returns true on OK.
bool show_inventory_dialog(wxWindow* parent, const InvPlan& plan, bool first_run)
{
    auto* store = GUI::wxGetApp().fila_manager_store();
    if (!store)
        return false;
    wxDialog dlg(parent, wxID_ANY, "SpoolEase spools in the Filament Manager", wxDefaultPosition, wxDefaultSize,
                 wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
    auto* top = new wxBoxSizer(wxVERTICAL);
    std::string intro = std::to_string(plan.add.size()) + " SpoolEase spool" + (plan.add.size() == 1 ? "" : "s") +
                        " to add to the Filament Manager, " + std::to_string(plan.check.size()) + " with a possible match to check. " +
                        std::to_string(plan.linked) + " already linked, " + std::to_string(plan.empty) + " empty and " +
                        std::to_string(plan.stock) + " unopened stock (not added), " + std::to_string(plan.deleted.size()) +
                        " deleted from the Filament Manager earlier (not added back unless ticked below).";
    if (first_run)
        intro += "\n\nAfter you press Add, new SpoolEase spools are added automatically. Turn this off in the SpoolEase menu.";
    if (!plan.twice.empty()) {
        std::string ids;
        for (const auto& id : plan.twice)
            ids += (ids.empty() ? "#" : ", #") + id;
        intro += "\n\nTwo Filament Manager entries carry the note of SpoolEase " + ids + "; remove one of the notes.";
    }
    auto* head = new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8(intro));
    head->Wrap(dlg.FromDIP(640));
    top->Add(head, 0, wxALL, dlg.FromDIP(10));

    auto* scroll = new wxScrolledWindow(&dlg, wxID_ANY);
    scroll->SetScrollRate(0, dlg.FromDIP(10));
    auto* col = new wxBoxSizer(wxVERTICAL);
    std::vector<std::pair<const StoreSpool*, wxCheckBox*>> adds;
    for (const auto* s : plan.add) {
        auto* cb = new wxCheckBox(scroll, wxID_ANY, wxString::FromUTF8("Add " + spool_text(*s)));
        cb->SetValue(true);
        col->Add(cb, 0, wxBOTTOM, dlg.FromDIP(4));
        adds.push_back({s, cb});
    }
    for (const auto* s : plan.deleted) {
        auto* cb = new wxCheckBox(scroll, wxID_ANY, wxString::FromUTF8("Add again (deleted earlier) " + spool_text(*s)));
        cb->SetValue(false);
        col->Add(cb, 0, wxBOTTOM, dlg.FromDIP(4));
        adds.push_back({s, cb});
    }
    std::vector<std::tuple<const StoreSpool*, std::vector<std::string>, wxChoice*>> checks;
    if (!plan.check.empty()) {
        col->AddSpacer(dlg.FromDIP(8));
        col->Add(new wxStaticText(scroll, wxID_ANY, "Possible matches: link to an existing entry, or add as a new one."), 0, wxBOTTOM, dlg.FromDIP(6));
        auto* grid = new wxFlexGridSizer(2, dlg.FromDIP(4), dlg.FromDIP(10));
        grid->AddGrowableCol(1, 1);
        for (const auto& [s, alike] : plan.check) {
            grid->Add(new wxStaticText(scroll, wxID_ANY, wxString::FromUTF8(spool_text(*s))), 0, wxALIGN_CENTER_VERTICAL);
            wxArrayString items;
            items.Add("Decide later");
            items.Add("Add as new");
            for (const auto& id : alike) {
                const auto* sp = store->get_spool(id);
                char w[48];
                std::snprintf(w, sizeof(w), " (%.0f g)", sp->net_weight);
                items.Add(wxString::FromUTF8("Link to " + sp->brand + " " + sp->material_type + " " + sp->color_name + w));
            }
            auto* ch = new wxChoice(scroll, wxID_ANY, wxDefaultPosition, wxDefaultSize, items);
            ch->SetSelection(0);
            grid->Add(ch, 1, wxEXPAND);
            checks.emplace_back(s, alike, ch);
        }
        col->Add(grid, 0, wxEXPAND);
    }
    scroll->SetSizer(col);
    scroll->FitInside();
    scroll->SetMinSize(wxSize(dlg.FromDIP(760), std::min(dlg.FromDIP(460), col->CalcMin().y + dlg.FromDIP(10))));
    top->Add(scroll, 1, wxEXPAND | wxLEFT | wxRIGHT, dlg.FromDIP(10));
    top->Add(dlg.CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, dlg.FromDIP(10));
    if (auto* ok = dynamic_cast<wxButton*>(dlg.FindWindow(wxID_OK)))
        ok->SetLabel(first_run ? "Add" : "Apply");
    if (auto* cancel = dynamic_cast<wxButton*>(dlg.FindWindow(wxID_CANCEL)))
        cancel->SetLabel("Not now");
    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();
    if (dlg.ShowModal() != wxID_OK)
        return false;

    int sent = 0, linked = 0;
    for (const auto& [s, cb] : adds)
        if (cb->GetValue() && send_create(*s))
            ++sent;
    std::set<std::string> used;
    for (const auto& [s, alike, ch] : checks) {
        const int sel = ch->GetSelection();
        if (sel == 1 && send_create(*s))
            ++sent;
        else if (sel >= 2 && sel - 2 < int(alike.size()) && used.insert(alike[sel - 2]).second)
            if (const auto* sp = store->get_spool(alike[sel - 2]); sp && write_mark(*sp, s->id, "picked in the inventory sync"))
                ++linked;
    }
    SPOOLEASE_LOG(info) << "SpoolEase: inventory sync sent " << sent << " new entries and " << linked << " links";
    return true;
}

class InventorySync : public wxEvtHandler
{
public:
    InventorySync() : m_timer(this) { Bind(wxEVT_TIMER, &InventorySync::on_timer, this); }
    void start()
    {
        if (!m_timer.IsRunning())
            m_timer.Start(60000);
    }
    // step: 0 idle; 1 waiting for the pull asked for before writing
    int         m_step{0};
    std::string m_pull_mark;
    bool        m_manual{false};

    void fetch(bool force)
    {
        std::lock_guard<std::mutex> lock(s_inv_mutex);
        if (s_inv_fetching || (!force && s_inv_loaded && std::chrono::steady_clock::now() - s_inv_time < std::chrono::minutes(10)))
            return;
        s_inv_fetching = true;
        std::thread([]() {
            std::string raw, error;
            std::vector<StoreSpool> inv;
            const bool ok = fetch_store_backup(raw, error) && parse_inventory(raw, inv, error);
            std::lock_guard<std::mutex> lock(s_inv_mutex);
            s_inv_fetching = false;
            if (ok) {
                s_inv        = std::move(inv);
                s_inv_loaded = true;
                s_inv_time   = std::chrono::steady_clock::now();
                s_inv_error.clear();
            } else {
                s_inv_error = error.empty() ? "could not read SpoolEase" : error;
                SPOOLEASE_LOG(warning) << "SpoolEase: inventory not read, nothing added: " << s_inv_error;
            }
        }).detach();
    }

    void tick()
    {
        auto* store = GUI::wxGetApp().fila_manager_store();
        auto* disp  = GUI::wxGetApp().fila_manager_cloud_disp();
        auto* agent = GUI::wxGetApp().getAgent();
        if (!store || !disp || !agent || !agent->is_user_login())
            return;
        if (!m_manual && !inventory_sync_enabled())
            return;
        fetch(false);
        std::vector<StoreSpool> inv;
        {
            std::lock_guard<std::mutex> lock(s_inv_mutex);
            if (!s_inv_loaded || s_inv_fetching)
                return;
            inv = s_inv;
        }
        if (disp->is_pulling() || disp->last_synced_at().empty())
            return;
        if (m_step == 0) {
            const InvPlan plan = make_inv_plan(inv, *store);
            if (plan.add.empty() && !(m_manual && (!plan.check.empty() || !plan.twice.empty() || !plan.deleted.empty()))) {
                if (m_manual) {
                    m_manual = false;
                    wxMessageBox(wxString::Format("Every opened SpoolEase spool is in the Filament Manager (%d linked, %d empty and %d unopened stock not added, %d deleted there earlier).",
                                                  plan.linked, plan.empty, plan.stock, int(plan.deleted.size())),
                                 "SpoolEase", wxOK | wxICON_INFORMATION);
                }
                return;
            }
            // Pull once more right before writing: another writer (the OrcaSlicer plugin, say) may have
            // added the same spools since the last pull.
            m_pull_mark = disp->last_synced_at();
            m_step      = 1;
            disp->enqueue_pull();
            return;
        }
        if (disp->last_synced_at() == m_pull_mark)
            return; // that pull has not finished yet
        m_step = 0;
        const InvPlan plan = make_inv_plan(inv, *store);
        for (const auto& id : plan.twice)
            SPOOLEASE_LOG(warning) << "SpoolEase: two Filament Manager entries carry SpoolEase #" << id << "; neither is trusted";
        auto* cfg       = GUI::wxGetApp().app_config;
        const bool confirmed = cfg && cfg->get("spoolease_fm_inventory_confirmed") == "1";
        if (m_manual || !confirmed) {
            const bool manual = m_manual;
            m_manual = false;
            if (!manual && s_inv_asked)
                return;
            s_inv_asked = true;
            if (show_inventory_dialog(wxTheApp->GetTopWindow(), plan, !confirmed) && cfg && !confirmed)
                cfg->set("spoolease_fm_inventory_confirmed", "1");
            return;
        }
        int sent = 0;
        for (const auto* s : plan.add)
            if (sent < 5 && send_create(*s))
                ++sent; // a few per minute; the rest follow on the next runs
        if (!plan.check.empty())
            SPOOLEASE_LOG(info) << "SpoolEase: " << plan.check.size()
                                << " SpoolEase spools have a possible match in the Filament Manager; see SpoolEase > Sync Spools to Filament Manager...";
    }

private:
    void on_timer(wxTimerEvent&) { tick(); }
    wxTimer m_timer;
};

InventorySync& inventory_sync()
{
    static InventorySync sync;
    return sync;
}

} // namespace

bool inventory_sync_enabled()
{
    auto* cfg = GUI::wxGetApp().app_config;
    return !cfg || cfg->get("spoolease_fm_inventory_sync") != "0";
}

void set_inventory_sync_enabled(bool on)
{
    if (auto* cfg = GUI::wxGetApp().app_config)
        cfg->set("spoolease_fm_inventory_sync", on ? "1" : "0");
    if (on)
        inventory_sync().start();
}

void start_inventory_sync()
{
    inventory_sync().start();
}

void sync_inventory_now(wxWindow& parent)
{
    auto* agent = GUI::wxGetApp().getAgent();
    if (!GUI::wxGetApp().fila_manager_store() || !GUI::wxGetApp().fila_manager_cloud_disp() || !agent || !agent->is_user_login()) {
        wxMessageBox("The Filament Manager is not available (it may be turned off, or you are not signed in to Bambu).", "SpoolEase",
                     wxOK | wxICON_INFORMATION, &parent);
        return;
    }
    auto& sync    = inventory_sync();
    sync.m_manual = true;
    sync.m_step   = 0;
    sync.fetch(true);
    sync.start();
    wxMessageBox("Reading SpoolEase and the Filament Manager. The list opens in a minute or so.", "SpoolEase", wxOK | wxICON_INFORMATION, &parent);
}

}} // namespace Slic3r::SpoolEase
