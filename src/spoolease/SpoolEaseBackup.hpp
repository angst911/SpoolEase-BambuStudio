#ifndef spoolEaseBackup_hpp_
#define spoolEaseBackup_hpp_

#include <string>

#include <wx/window.h>

namespace Slic3r { namespace SpoolEase {

void backup_to_local_disk(wxWindow& parent);
void start_automatic_backup_scheduler();
// The console's store backup as sent (blocking; call from a worker thread).
bool fetch_store_backup(std::string& data, std::string& error);

}} // namespace Slic3r::SpoolEase

#endif // spoolEaseBackup_hpp_
