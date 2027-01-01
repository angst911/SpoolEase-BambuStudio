#ifndef spoolEaseKValues_hpp_
#define spoolEaseKValues_hpp_

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <wx/panel.h>

class wxCheckBox;
class wxStaticText;

namespace Slic3r {
class MachineObject;

namespace SpoolEase {

// One sliced filament mapped to a slot, and the printer nozzle (physical extruder) it prints with.
struct KSlotUse
{
    std::string ams_id;
    std::string slot_id;
    int         extruder{-1};
};

// What one used slot holds now and the K profile it should hold for this print.
struct KPlanRow
{
    std::string ams_id;
    std::string slot_id;
    std::string label;
    std::string spool_id;
    std::string spool_name;
    std::string filament_id;   // filament id sent with the selection
    std::string nozzle_text;
    int         extruder{-1};
    float       diameter{0.f};
    int         volume_type{-1};
    int         tray_id{-1};
    int         now{-1};
    int         want{-1};
    bool        planned{false};  // want is meaningful
    bool        change{false};
    std::string now_text;
    std::string want_text;
    std::string why;
};

// Print dialog section: shows the K each used slot will get from SpoolEase and, when the box is
// ticked, selects those K profiles on the printer as the print is sent. Uses the printer's own
// K table and the same selection command as the AMS slot settings; no printer address or code.
class KValuesPanel : public wxPanel
{
public:
    explicit KValuesPanel(wxWindow* parent);

    // Called from the dialog's refresh timer. printer_calibrates: flow dynamics calibration is
    // switched on for this print, so the printer measures K itself. Returns true when the panel
    // changed size or visibility and the dialog should lay out again.
    bool update(MachineObject* obj, const std::vector<KSlotUse>& uses, bool printer_calibrates);

    // True about once a second; the dialog's timer runs much faster than K needs refreshing.
    bool due();

    // Selects the planned K profiles on the printer if the box is ticked. Re-plans from the
    // printer's and SpoolEase's current state first. Returns the number of selections sent.
    int apply(MachineObject* obj, const std::vector<KSlotUse>& uses, bool printer_calibrates);

private:
    wxCheckBox*           m_check{nullptr};
    wxStaticText*         m_lines{nullptr};
    std::string           m_text;
    bool                  m_shown{false};
    std::chrono::steady_clock::time_point m_last_update{};
};

}} // namespace Slic3r::SpoolEase

#endif // spoolEaseKValues_hpp_
