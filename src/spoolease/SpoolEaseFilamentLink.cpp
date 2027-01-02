#include "SpoolEaseFilamentLink.hpp"

#include "SpoolEaseConfig.hpp"
#include "SpoolEaseInventory.hpp"
#include "SpoolEaseLog.hpp"

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/fila_manager/wgtFilaManagerCloudDispatcher.h"
#include "slic3r/GUI/fila_manager/wgtFilaManagerStore.h"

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

// "PLA", "PLA+" and "PLA Plus" are one material family; the series/subtype carries the rest.
std::string plain_material(const std::string& material)
{
    std::string m = plain_name(material);
    if (m.size() > 6 && m.compare(m.size() - 4, 4, "plus") == 0)
        m.erase(m.size() - 4);
    return m;
}

enum class Likeness { Other, Near, Same };

// How closely a Filament Manager spool matches the SpoolEase spool: Same when brand, material and
// colour agree (where both give them), Near when only the material does, Other otherwise.
Likeness likeness(const SlotInventory& inv, const GUI::FilamentSpool& sp)
{
    if (plain_material(inv.material_type) != plain_material(sp.material_type))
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

    auto consider = [&](const DevAmsTray& tray) {
        // A clean read: the tray is present, done reading, and reports a Bambu spool by its tag.
        if (!tray.is_exists || !tray.is_bbl || tray.is_reading(obj) || !GUI::FilamentSpool::is_valid_tag_uid(tray.uuid))
            return;
        const DevAmsSlotId id = tray.get_ams_slot_id();
        const auto inv = slot_inventory(dev_id, std::to_string(id.first), std::to_string(id.second));
        if (!inv || inv->spool_id.empty())
            return;
        const GUI::FilamentSpool* tagged = store->find_by_tag_uid(tray.uuid);
        if (!tagged || s_learned.count(tagged->spool_id))
            return;
        if (!marked_id(tagged->note).empty())
            return; // linked already (to this spool or, deliberately, to another)
        if (find_marked(*store, inv->spool_id))
            return; // SpoolEase's spool is linked to some other Filament Manager spool
        // The AMS 2 Pro shares one reader between slots and can report a neighbour's tag; only
        // learn when SpoolEase's record of the slot is the same filament as the tag says.
        if (!looks_alike(*inv, *tagged) || plain_brand(inv->brand) != "bambu")
            return;
        if (plain_name(tray.m_fila_type) != plain_name(tagged->material_type))
            return;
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
        std::vector<std::string>         candidates; // Filament Manager spool ids: look-alikes, same material, the rest
        size_t                           exact{0};
        size_t                           near{0};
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
        r.slot = s;
        // Every unlinked, unarchived spool is offered; the likeliest come first. The user decides.
        std::vector<std::string> near, other;
        for (const auto& id : store->all_spool_ids()) {
            const auto* sp = store->get_spool(id);
            if (!sp || taken.count(id) || sp->status == "archived")
                continue;
            const Likeness l = likeness(s.inv, *sp);
            (l == Likeness::Same ? r.candidates : l == Likeness::Near ? near : other).push_back(id);
        }
        r.exact = r.candidates.size();
        r.candidates.insert(r.candidates.end(), near.begin(), near.end());
        r.near = r.candidates.size();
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
            std::string text = std::string(ci < r.exact ? "" : ci < r.near ? "(other brand/colour) " : "(other material) ") + sp->brand + " " + sp->material_type + (sp->series.empty() ? "" : " " + sp->series) + " " + sp->color_name;
            char buf[48];
            std::snprintf(buf, sizeof(buf), "  (%.0f g left)", sp->net_weight);
            text += buf;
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

}} // namespace Slic3r::SpoolEase
