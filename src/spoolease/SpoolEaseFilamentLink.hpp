#ifndef spoolEaseFilamentLink_hpp_
#define spoolEaseFilamentLink_hpp_

#include <string>

class wxWindow;

namespace Slic3r {
class MachineObject;
namespace GUI {
class wgtFilaManagerStore;
struct FilamentSpool;
}

namespace SpoolEase {

// Links between SpoolEase spools and Bambu Filament Manager spools. A link is the text
// "SpoolEase #<id>" in the Filament Manager spool's note (the same mark the OrcaSlicer
// SpoolEase plugin writes), so it lives in the Bambu cloud and survives reinstalls.

// The Filament Manager spool that SpoolEase says is loaded in this slot, or nullptr when
// SpoolEase has no spool there or no Filament Manager spool carries its mark.
const GUI::FilamentSpool* linked_fila_spool(const GUI::wgtFilaManagerStore& store,
                                            const std::string&              dev_id,
                                            const std::string&              ams_id,
                                            const std::string&              slot_id);

// Called on each printer update. When the AMS has cleanly read a Bambu RFID spool that the
// Filament Manager knows by its tag, and SpoolEase holds the same kind of spool in that slot,
// the Filament Manager spool gets SpoolEase's mark. Never touches a spool that already has one.
void learn_fila_links(MachineObject* obj);

// LAN-mode printers: Bambu's own automatic adding of RFID spools needs the printer on the cloud.
// This adds a cleanly read Bambu spool the Filament Manager doesn't know (by its tag) through the
// same create call as Add Filament > Read from AMS, which only needs the Bambu sign-in. The tag
// must read the same in one slot for 15 s and in no other slot; a spool deleted from the Filament
// Manager this session is not added back; a failed create is retried twice, 5 minutes apart.
void auto_add_lan_rfid_spools(MachineObject* obj);
bool auto_add_enabled();
void set_auto_add_enabled(bool on);

// SpoolEase menu: lists loaded SpoolEase spools that have no Filament Manager link, with the
// look-alike Filament Manager spools for each, and writes the marks the user confirms.
void show_fila_link_dialog(wxWindow& parent);

}} // namespace Slic3r::SpoolEase

#endif // spoolEaseFilamentLink_hpp_
