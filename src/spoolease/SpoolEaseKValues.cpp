#include "SpoolEaseKValues.hpp"

#include "SpoolEaseBackup.hpp"
#include "SpoolEaseConfig.hpp"
#include "SpoolEaseInventory.hpp"
#include "SpoolEaseLog.hpp"

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/DeviceCore/DevCalib.h"
#include "slic3r/GUI/DeviceCore/DevConfigUtil.h"
#include "slic3r/GUI/DeviceCore/DevExtruderSystem.h"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevNozzleSystem.h"
#include "slic3r/GUI/DeviceCore/DevNozzleRack.h"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Calib.hpp"

#include <nlohmann/json.hpp>

#include <wx/checkbox.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <thread>
#include <tuple>

namespace Slic3r { namespace SpoolEase {

namespace {

constexpr const char* config_key = "spoolease_set_k";
constexpr auto store_max_age = std::chrono::seconds(60);
constexpr auto store_retry_after = std::chrono::seconds(20);

struct SavedK
{
    std::string name;
    float       k{0.f};
};

// (printer serial, extruder, nozzle id such as "HS00-0.4") -> K saved on the spool.
using SpoolK = std::map<std::tuple<std::string, int, std::string>, SavedK>;

struct StoreK
{
    std::map<std::string, SpoolK> by_spool;
};

std::mutex                    s_mutex;
std::shared_ptr<const StoreK> s_store;
std::string                   s_store_error;
std::chrono::steady_clock::time_point s_store_time;
std::chrono::steady_clock::time_point s_attempt_time;
bool                          s_fetching{false};

float to_float(const nlohmann::json& v)
{
    try {
        if (v.is_number())
            return v.get<float>();
        if (v.is_string())
            return std::stof(v.get<std::string>());
    } catch (...) {
    }
    return NAN;
}

std::shared_ptr<StoreK> parse_store(const std::string& raw, std::string& error)
{
    static const std::regex ext_path(R"(/store/SPOOLS\.EXT/\d+/(\d+)\.JSN)");
    auto out = std::make_shared<StoreK>();

    size_t pos = raw.find('\n');
    if (pos == std::string::npos) {
        error = "The SpoolEase backup is empty.";
        return nullptr;
    }
    ++pos;
    while (pos < raw.size()) {
        size_t end = raw.find('\n', pos);
        if (end == std::string::npos)
            end = raw.size();
        std::string line = raw.substr(pos, end - pos);
        pos = end + 1;
        line.erase(0, line.find_first_not_of(" \t\r"));
        if (line.empty())
            continue;

        std::string path;
        size_t      length = 0;
        try {
            const auto head = nlohmann::json::parse(line);
            path   = head.at("path").get<std::string>();
            length = head.at("length").get<size_t>();
        } catch (...) {
            error = "The SpoolEase backup format has changed; K values are not read.";
            return nullptr;
        }
        if (pos + length > raw.size()) {
            error = "The SpoolEase backup was cut short.";
            return nullptr;
        }
        const std::string body = raw.substr(pos, length);
        pos += length;

        std::smatch m;
        if (!std::regex_match(path, m, ext_path))
            continue;
        try {
            const auto j = nlohmann::json::parse(body);
            if (!j.contains("k_info") || !j["k_info"].is_object())
                continue;
            SpoolK& spool = out->by_spool[m[1].str()];
            for (const auto& [dev, p] : j["k_info"].at("printers").items())
                for (const auto& [ext, e] : p.at("extruders").items())
                    for (const auto& [dia, d] : e.at("diameters").items())
                        for (const auto& [nozzle, k] : d.at("nozzles").items()) {
                            SavedK saved;
                            saved.name = k.contains("name") && k["name"].is_string() ? k["name"].get<std::string>() : std::string();
                            saved.k    = k.contains("k_value") ? to_float(k["k_value"]) : NAN;
                            spool[{dev, std::stoi(ext), nozzle.empty() ? "HS00-" + dia : nozzle}] = saved;
                        }
        } catch (...) {
            continue; // one odd spool record should not hide the others
        }
    }
    return out;
}

// Starts a background fetch of the SpoolEase store when the cached copy is old.
void request_store(bool force)
{
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_fetching)
            return;
        if (!force && s_store && now - s_store_time < store_max_age)
            return;
        if (!force && !s_store_error.empty() && now - s_attempt_time < store_retry_after)
            return;
        s_fetching     = true;
        s_attempt_time = now;
    }

    std::thread([]() {
        std::string raw, error;
        std::shared_ptr<StoreK> store;
        if (fetch_store_backup(raw, error))
            store = parse_store(raw, error);

        std::lock_guard<std::mutex> lock(s_mutex);
        s_fetching = false;
        if (store) {
            s_store       = store;
            s_store_time  = std::chrono::steady_clock::now();
            s_store_error.clear();
            SPOOLEASE_LOG(info) << "SpoolEase: K values loaded for " << store->by_spool.size() << " spools";
        } else {
            s_store_error = error.empty() ? std::string("Could not read SpoolEase.") : error;
            SPOOLEASE_LOG(warning) << "SpoolEase: K values not loaded: " << s_store_error;
        }
    }).detach();
}

std::shared_ptr<const StoreK> current_store(std::string& error)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    error = s_store_error;
    return s_store;
}

std::string slot_label(int ams, int slot)
{
    if (ams == VIRTUAL_TRAY_MAIN_ID)
        return "Ext";
    if (ams == VIRTUAL_TRAY_DEPUTY_ID)
        return "Ext-L";
    if (ams >= 128)
        return std::string("HT-") + char('A' + ams - 128);
    if (ams >= 0 && ams < 26)
        return std::string(1, char('A' + ams)) + std::to_string(slot + 1);
    return "?";
}

std::string diameter_text(float d)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.2f", d);
    std::string s = buf;
    while (!s.empty() && s.back() == '0')
        s.pop_back();
    if (!s.empty() && s.back() == '.')
        s.push_back('0');
    return s;
}

char flow_letter(NozzleFlowType flow)
{
    switch (flow) {
    case NozzleFlowType::H_FLOW: return 'H';
    case NozzleFlowType::U_FLOW: return 'U';
    case NozzleFlowType::T_FLOW: return 'T';
    case NozzleFlowType::E_FLOW: return 'B';
    default: return 'S';
    }
}

std::string plain(const std::string& name)
{
    std::string out;
    for (unsigned char c : name)
        if (std::isalnum(c))
            out.push_back(char(std::tolower(c)));
    return out;
}

// The printer's profile for a K saved on a spool. Not by its number: the printer gives the
// number of a deleted profile to the next new one.
const PACalibResult* find_profile(const SavedK& saved, const std::vector<PACalibResult>& choices)
{
    const std::vector<std::function<bool(const PACalibResult&)>> tests = {
        [&](const PACalibResult& p) { return p.name == saved.name; },
        [&](const PACalibResult& p) { return !saved.name.empty() && plain(p.name) == plain(saved.name); },
        [&](const PACalibResult& p) { return !std::isnan(saved.k) && std::fabs(p.k_value - saved.k) < 0.0005f; },
    };
    for (const auto& test : tests) {
        const PACalibResult* found = nullptr;
        int count = 0;
        for (const auto& p : choices)
            if (test(p)) {
                found = &p;
                ++count;
            }
        if (count == 1)
            return found;
        if (count > 1)
            return nullptr;
    }
    return nullptr;
}

std::string describe(const PACalibResult* p, int index)
{
    if (p) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "K %.3f", p->k_value);
        return std::string(buf) + " \"" + p->name + "\"";
    }
    return index < 0 ? std::string("printer default") : "unknown profile " + std::to_string(index);
}

struct PlanResult
{
    std::vector<KPlanRow> rows;
    std::string           status; // shown instead of rows when not empty
};

PlanResult plan(MachineObject* obj, const std::vector<KSlotUse>& uses)
{
    PlanResult result;
    if (!obj || uses.empty())
        return result;

    DevCalib* calib = obj->GetCalib();
    if (!calib || !calib->IsVersionInited()) {
        result.status = "This printer does not report K profiles.";
        return result;
    }
    if (auto rack = obj->GetNozzleRack(); rack && rack->IsSupported()) {
        result.status = "Printers with a nozzle rack are not supported yet.";
        return result;
    }

    std::string store_error;
    const auto store = current_store(store_error);
    if (!store) {
        result.status = store_error.empty() ? "Reading K values from SpoolEase..." : "SpoolEase K values unavailable: " + store_error;
        return result;
    }
    if (!calib->IsPAHistoryReady()) {
        result.status = "Waiting for the printer's K profiles...";
        return result;
    }

    std::map<std::pair<int, int>, std::set<int>> by_slot;
    for (const auto& u : uses) {
        int ams = -1, slot = -1;
        try {
            ams  = std::stoi(u.ams_id);
            slot = std::stoi(u.slot_id.empty() ? "0" : u.slot_id);
        } catch (...) {
            continue;
        }
        by_slot[{ams, slot}].insert(u.extruder);
    }

    const std::string dev      = obj->get_dev_id();
    const bool        multi    = obj->is_multi_extruders();
    const auto        history  = calib->GetPaHistoryFilter();
    auto*             fila     = obj->GetFilaSystem().get();
    DevExtderSystem*  extders  = obj->GetExtderSystem();

    for (const auto& [key, extruders] : by_slot) {
        const int ams = key.first, slot = key.second;
        KPlanRow row;
        row.ams_id  = std::to_string(ams);
        row.slot_id = std::to_string(slot);
        row.label   = slot_label(ams, slot);
        row.tray_id = fila ? fila->GetTrayIdByAmsSlotId(ams, slot) : -1;

        std::optional<DevAmsTray> tray;
        if (fila) {
            if (ams == VIRTUAL_TRAY_MAIN_ID || ams == VIRTUAL_TRAY_DEPUTY_ID)
                tray = fila->GetVirtualTray(row.ams_id);
            else if (DevAmsTray* t = fila->GetAmsTray(row.ams_id, row.slot_id))
                tray = *t;
        }
        if (!tray) {
            row.why = "the printer has not reported this slot";
            result.rows.push_back(row);
            continue;
        }
        row.now         = tray->cali_idx;
        row.filament_id = tray->setting_id;
        row.now_text    = describe(history.find_by_cali_idx(row.now), row.now);

        const std::optional<SlotInventory> inv = slot_inventory(dev, row.ams_id, row.slot_id);
        if (inv) {
            row.spool_id   = inv->spool_id;
            row.spool_name = display_spool_details(*inv);
        }

        if (extruders.size() > 1) {
            row.why = "used by both nozzles, but a slot holds only one K";
            result.rows.push_back(row);
            continue;
        }
        const int ext = *extruders.begin();
        if (ext < 0 || (multi && ext > 1)) {
            row.why = "the slice does not say which nozzle it uses";
            result.rows.push_back(row);
            continue;
        }
        row.extruder = ext;
        const NozzleFlowType     flow  = extders ? extders->GetNozzleFlowType(ext) : NozzleFlowType::NONE_FLOWTYPE;
        const NozzleDiameterType dtype = extders ? extders->GetNozzleDiameterType(ext) : NozzleDiameterType::NONE_DIAMETER_TYPE;
        row.diameter    = extders ? extders->GetNozzleDiameter(ext) : 0.f;
        row.volume_type = flow == NozzleFlowType::NONE_FLOWTYPE ? -1 : int(DevNozzle::ToNozzleVolumeType(flow));
        const std::string nozzle_id = std::string("H") + flow_letter(flow) + "00-" + diameter_text(row.diameter);
        // The printer model's own name for the nozzle: "left"/"right" on the H2 family,
        // "main"/"auxiliary" on the X2D (where extruder 1, the left one, is the main nozzle).
        row.nozzle_text = (multi ? DevPrinterConfigUtil::get_toolhead_display_name(obj->printer_type, ext, ToolHeadComponent::Nozzle, ToolHeadNameCase::LowerCase)
                                 : std::string("nozzle")) + " " + nozzle_id;

        if (dtype == NozzleDiameterType::NONE_DIAMETER_TYPE) {
            row.why = "the printer has not reported the nozzle size";
            result.rows.push_back(row);
            continue;
        }
        if (row.filament_id.empty()) {
            row.why = "the slot has no filament type set on the printer";
            result.rows.push_back(row);
            continue;
        }
        if (inv && row.spool_id.empty()) {
            row.why = "SpoolEase has no spool in this slot";
            result.rows.push_back(row);
            continue;
        }
        if (!inv) {
            row.why = "SpoolEase does not know this slot";
            result.rows.push_back(row);
            continue;
        }

        PaHistoryFilter filter = calib->GetPaHistoryFilter();
        filter.set_filament_id(row.filament_id)
            .set_nozzle_diameter(dtype)
            .set_extruder_id(multi ? std::optional<int>(ext) : std::nullopt)
            .set_nozzle_volume_type(flow == NozzleFlowType::NONE_FLOWTYPE ? std::nullopt : std::optional<NozzleVolumeType>(DevNozzle::ToNozzleVolumeType(flow)));
        const std::vector<PACalibResult> fits = filter.get();

        // The K saved on the spool for this printer and nozzle. Single-nozzle printers: any extruder number.
        const SavedK* saved = nullptr;
        if (auto s = store->by_spool.find(row.spool_id); s != store->by_spool.end()) {
            for (const auto& [k, v] : s->second) {
                const auto& [k_dev, k_ext, k_nozzle] = k;
                if (k_dev == dev && k_nozzle == nozzle_id && (!multi || k_ext == ext)) {
                    saved = &v;
                    break;
                }
            }
        }

        const PACalibResult* match = saved ? find_profile(*saved, fits) : nullptr;
        if (match) {
            row.want        = match->cali_idx;
            row.filament_id = match->filament_id.empty() ? row.filament_id : match->filament_id;
            row.why         = "saved in SpoolEase";
        } else {
            row.why = saved ? "SpoolEase's K profile \"" + saved->name + "\" is not on the printer for this nozzle"
                            : "no K saved in SpoolEase for this nozzle";
            const bool keep = std::any_of(fits.begin(), fits.end(), [&](const PACalibResult& p) { return p.cali_idx == row.now; });
            row.want = keep ? row.now : -1;
            if (!keep && row.now >= 0)
                row.why += "; the slot holds another filament's or nozzle's K";
        }
        row.planned   = true;
        row.want_text = describe(history.find_by_cali_idx(row.want), row.want);
        row.change    = row.want != row.now;
        result.rows.push_back(row);
    }
    return result;
}

std::string row_text(const KPlanRow& r)
{
    std::string who = r.label;
    if (!r.spool_id.empty())
        who += " (#" + display_spool_id(r.spool_id) + ")";
    if (!r.nozzle_text.empty())
        who += ", " + r.nozzle_text;
    if (!r.planned)
        return who + ": not set, " + r.why;
    if (r.change)
        return who + ": " + r.now_text + " \u2192 " + r.want_text + " (" + r.why + ")";
    return who + ": keeps " + r.now_text + " (" + r.why + ")";
}

bool setting_enabled()
{
    AppConfig* config = GUI::wxGetApp().app_config;
    return !config || config->get(config_key) != "0";
}

} // namespace

KValuesPanel::KValuesPanel(wxWindow* parent) : wxPanel(parent, wxID_ANY)
{
    SetBackgroundColour(*wxWHITE);
    auto* sizer = new wxBoxSizer(wxVERTICAL);

    m_check = new wxCheckBox(this, wxID_ANY, wxString("Set K (flow dynamics) from SpoolEase when the print is sent"));
    m_check->SetBackgroundColour(*wxWHITE);
    m_check->SetValue(setting_enabled());
    m_check->SetToolTip(wxString("Selects the printer's K profile saved in SpoolEase for each slot this print uses, "
                          "matched to the nozzle that slot feeds."));
    m_check->Bind(wxEVT_CHECKBOX, [](wxCommandEvent& e) {
        if (AppConfig* config = GUI::wxGetApp().app_config)
            config->set(config_key, e.IsChecked() ? "1" : "0");
        e.Skip();
    });

    m_lines = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_lines->SetBackgroundColour(*wxWHITE);
    m_lines->SetForegroundColour(wxColour(0x6B, 0x6B, 0x6B));

    sizer->Add(m_check, 0, wxBOTTOM, FromDIP(2));
    sizer->Add(m_lines, 0, wxLEFT, FromDIP(20));
    SetSizer(sizer);
    Hide();
}

bool KValuesPanel::due()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - m_last_update < std::chrono::seconds(1))
        return false;
    m_last_update = now;
    return true;
}

bool KValuesPanel::update(MachineObject* obj, const std::vector<KSlotUse>& uses, bool printer_calibrates)
{
    const bool configured = console_config(false, "k values").has_value();
    const bool show       = configured && obj && !uses.empty();

    std::string text;
    if (show) {
        request_store(false);
        if (DevCalib* calib = obj->GetCalib(); calib && calib->IsVersionExpired() && obj->is_security_control_ready()) {
            if (calib->PrepareFetchQueue())
                calib->SyncCalibVersion();
        }
        if (DevCalib* calib = obj->GetCalib())
            calib->SendNextFetch();

        if (printer_calibrates) {
            text = "Flow dynamics calibration is on, so the printer measures K itself; SpoolEase K is not sent.";
        } else {
            const PlanResult p = plan(obj, uses);
            if (!p.status.empty())
                text = p.status;
            for (const auto& r : p.rows)
                text += (text.empty() ? "" : "\n") + row_text(r);
        }
    }

    bool layout = false;
    if (show != m_shown) {
        Show(show);
        m_shown = show;
        layout  = true;
    }
    if (text != m_text) {
        m_text = text;
        m_lines->SetLabel(wxString::FromUTF8(text));
        m_lines->Wrap(FromDIP(640));
        layout = true;
        Layout();
        Fit();
    }
    return layout;
}

int KValuesPanel::apply(MachineObject* obj, const std::vector<KSlotUse>& uses, bool printer_calibrates)
{
    if (!m_shown || !m_check->GetValue() || printer_calibrates || !obj)
        return 0;
    if (obj->is_in_printing()) {
        SPOOLEASE_LOG(info) << "SpoolEase: K not sent, the printer is busy";
        return 0;
    }

    const PlanResult p = plan(obj, uses);
    int sent = 0;
    for (const auto& r : p.rows) {
        if (!r.planned || !r.change)
            continue;
        PACalibIndexInfo info;
        info.tray_id            = r.tray_id;
        info.ams_id             = std::stoi(r.ams_id);
        info.slot_id            = std::stoi(r.slot_id);
        info.cali_idx           = r.want;
        info.filament_id        = r.filament_id;
        info.nozzle_diameter    = r.diameter;
        info.extruder_id        = std::max(0, r.extruder);
        info.nozzle_volume_type = r.volume_type < 0 ? NozzleVolumeType::nvtStandard : NozzleVolumeType(r.volume_type);
        const int rc = obj->commnad_select_pa_calibration(info);
        SPOOLEASE_LOG(info) << "SpoolEase: K select " << r.label << " cali_idx " << r.now << " -> " << r.want
                            << " filament " << r.filament_id << " ext " << r.extruder << " rc=" << rc;
        if (rc == 0)
            ++sent;
    }
    return sent;
}

}} // namespace Slic3r::SpoolEase
