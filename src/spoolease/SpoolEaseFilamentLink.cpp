#include "SpoolEaseFilamentLink.hpp"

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
#include <set>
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
    std::string c = plain_name(colour);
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

}} // namespace Slic3r::SpoolEase
