#include "MCPTools.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <vector>

#include <boost/algorithm/string.hpp>
#include <boost/beast/core/detail/base64.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>

#include <miniz.h>
#include <wx/fontenum.h>
#include <wx/utils.h>

#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoText.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/ObjectDataViewModel.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "libslic3r/CutUtils.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

namespace Slic3r {
namespace GUI {
namespace MCPTools {

const char* const IMAGE_KEY = "_image_png_base64";

namespace {

using json = nlohmann::json;
namespace fs = boost::filesystem;

json error(const std::string& message) { return {{"error", message}}; }

// ---------------------------------------------------------------------------------------------
// Argument helpers
// ---------------------------------------------------------------------------------------------

bool arg_int(const json& args, const char* key, int& out)
{
    const auto it = args.find(key);
    if (it == args.end() || it->is_null())
        return false;
    if (it->is_number_integer()) {
        out = it->get<int>();
        return true;
    }
    if (it->is_number_float()) {
        const double v = it->get<double>();
        if (std::floor(v) == v && std::abs(v) < 1e9) {
            out = static_cast<int>(v);
            return true;
        }
    }
    throw std::invalid_argument(std::string("'") + key + "' must be a whole number");
}

bool arg_string(const json& args, const char* key, std::string& out)
{
    const auto it = args.find(key);
    if (it == args.end() || it->is_null())
        return false;
    if (!it->is_string())
        throw std::invalid_argument(std::string("'") + key + "' must be a string");
    out = it->get<std::string>();
    return true;
}

bool arg_bool(const json& args, const char* key, bool fallback)
{
    const auto it = args.find(key);
    if (it == args.end() || it->is_null())
        return fallback;
    if (!it->is_boolean())
        throw std::invalid_argument(std::string("'") + key + "' must be true or false");
    return it->get<bool>();
}

Plater*        plater() { return wxGetApp().plater(); }
PartPlateList& plates() { return plater()->get_partplate_list(); }

// Plate from args[key], or the current plate when it is not given.
// Arrange, orient and other plater jobs run through Plater's job group, which the UI worker's
// is_idle() does not cover. A job's own running flag is set on its thread and cleared before
// finalize() writes the result back, so neither covers the whole job either. Job::start() holds
// the busy cursor from the start until finalize() has run, so wxIsBusy() closes both gaps.
bool jobs_busy()
{
    return !plater()->get_ui_job_worker().is_idle() || plater()->is_any_job_running() || wxIsBusy();
}

const char* const BUSY_MSG = "Bambu Studio is running a job (arranging?). Retry when list_plates no longer shows 'busy'.";

int resolve_plate(const json& args, const char* key, std::string& err)
{
    int idx = plates().get_curr_plate_index();
    if (arg_int(args, key, idx)) {
        const int count = plates().get_plate_count();
        if (idx < 0 || idx >= count) {
            err = "Plate " + std::to_string(idx) + " does not exist. Plates are 0 to " + std::to_string(count - 1) + ".";
            return -1;
        }
    }
    return idx;
}

// Object from object_index or object_name.
int resolve_object(const json& args, std::string& err)
{
    const Model& model = plater()->model();
    int          idx   = -1;
    std::string  name;
    long long oid = 0;
    if (const auto it = args.find("object_id"); it != args.end()) {
        if (!it->is_number_integer() || (oid = it->get<long long>()) <= 0) {
            err = "object_id must be a positive integer, as in list_objects.";
            return -1;
        }
        for (size_t i = 0; i < model.objects.size(); ++i)
            if ((long long) model.objects[i]->id().id == oid)
                return int(i);
        err = "No object has id " + std::to_string(oid) + " (it may have been deleted). Call list_objects.";
        return -1;
    }
    if (arg_int(args, "object_index", idx)) {
        if (idx < 0 || idx >= int(model.objects.size())) {
            err = "Object " + std::to_string(idx) + " does not exist. Objects are 0 to " + std::to_string(int(model.objects.size()) - 1) + ".";
            return -1;
        }
        return idx;
    }
    if (arg_string(args, "object_name", name)) {
        int found = -1;
        for (size_t i = 0; i < model.objects.size(); ++i)
            if (model.objects[i]->name == name) {
                if (found >= 0) {
                    err = "Several objects are named '" + name + "'. Use object_index.";
                    return -1;
                }
                found = int(i);
            }
        if (found < 0)
            err = "No object is named '" + name + "'.";
        return found;
    }
    err = "Give object_id, object_index or object_name.";
    return -1;
}

bool is_network_path(const std::string& raw)
{
    return boost::starts_with(raw, "\\\\") || boost::starts_with(raw, "//");
}

std::string lower_extension(const fs::path& p)
{
    std::string name = boost::algorithm::to_lower_copy(p.filename().string());
    if (boost::ends_with(name, ".gcode.3mf"))
        return ".gcode.3mf";
    return boost::algorithm::to_lower_copy(p.extension().string());
}

// A local file the tool may write: absolute, existing folder, an allowed extension, and not
// replacing a file unless asked to.
bool output_path(const std::string& raw, const std::vector<std::string>& extensions, bool overwrite, fs::path& out, std::string& err)
{
    if (raw.empty() || is_network_path(raw)) {
        err = "file_path must be an absolute path on a local drive.";
        return false;
    }
    out = fs::path(boost::nowide::widen(raw));
    if (!out.is_absolute()) {
        err = "file_path must be an absolute path.";
        return false;
    }
    const std::string ext = lower_extension(out);
    if (std::find(extensions.begin(), extensions.end(), ext) == extensions.end()) {
        err = "file_path must end in " + boost::algorithm::join(extensions, " or ") + ".";
        return false;
    }
    boost::system::error_code ec;
    if (!fs::is_directory(out.parent_path(), ec)) {
        err = "The folder of file_path does not exist.";
        return false;
    }
    if (fs::exists(out, ec) && !overwrite) {
        err = "The file already exists. Pass overwrite: true to replace it.";
        return false;
    }
    return true;
}

std::string u8(const fs::path& p) { return boost::nowide::narrow(p.wstring()); }

// ---------------------------------------------------------------------------------------------
// Description helpers
// ---------------------------------------------------------------------------------------------

json size_json(const Vec3d& size)
{
    auto r = [](double v) { return std::round(v * 100.) / 100.; };
    return {r(size.x()), r(size.y()), r(size.z())};
}

int object_plate(int obj_idx) { return plates().find_instance_belongs(obj_idx, 0); }

std::string volume_type(ModelVolumeType type)
{
    switch (type) {
    case ModelVolumeType::MODEL_PART: return "part";
    case ModelVolumeType::NEGATIVE_VOLUME: return "negative_volume";
    case ModelVolumeType::PARAMETER_MODIFIER: return "modifier";
    case ModelVolumeType::SUPPORT_BLOCKER: return "support_blocker";
    case ModelVolumeType::SUPPORT_ENFORCER: return "support_enforcer";
    default: return "other";
    }
}

int object_extruder(const ModelObject* obj)
{
    const ConfigOption* opt = obj->config.option("extruder");
    return opt ? opt->getInt() : 0;
}

json object_json(int idx)
{
    const ModelObject* obj  = plater()->model().objects[idx];
    json               j    = {{"id", (long long) obj->id().id}, {"index", idx}, {"name", obj->name}, {"plate_index", object_plate(idx)}};
    j["size_mm"]            = size_json(obj->instance_bounding_box(0).size());
    j["parts"]              = obj->volumes.size();
    j["filament"]           = object_extruder(obj);
    j["setting_overrides"]  = obj->config.get().keys().size();
    if (obj->instances.size() > 1)
        j["instances"] = obj->instances.size();
    if (!obj->instances.empty() && !obj->instances.front()->printable)
        j["printable"] = false;
    return j;
}

json config_value(const DynamicPrintConfig& config, const std::string& key)
{
    if (!config.has(key))
        return nullptr;
    return config.opt_serialize(key);
}

// Active warnings and errors in Bambu Studio's notification area.
json notification_texts()
{
    json out = json::array();
    if (NotificationManager* nm = plater()->get_notification_manager())
        for (const auto& item : nm->get_active_warning_texts())
            out.push_back({{"level", item.first >= int(NotificationManager::NotificationLevel::ErrorNotificationLevel) ? "error" : "warning"},
                           {"text", item.second}});
    return out;
}

json slice_warnings(const GCodeProcessorResult* result)
{
    json out = json::array();
    if (!result)
        return out;
    for (const auto& w : result->warnings) {
        json j = {{"level", w.level >= 2 ? "error" : w.level == 1 ? "warning" : "tip"}, {"code", w.msg}};
        if (!w.params.empty())
            j["details"] = w.params;
        out.push_back(j);
    }
    return out;
}

json preset_names(const PresetBundle& bundle)
{
    json filaments = json::array();
    for (size_t i = 0; i < bundle.filament_presets.size(); ++i)
        filaments.push_back({{"slot", i + 1}, {"preset", bundle.filament_presets[i]}});
    return {{"printer", bundle.printers.get_selected_preset().name},
            {"process", bundle.prints.get_selected_preset().name},
            {"filaments", filaments}};
}

PresetCollection* collection(PresetBundle& bundle, const std::string& type)
{
    if (type == "printer")
        return &bundle.printers;
    if (type == "process")
        return &bundle.prints;
    if (type == "filament")
        return &bundle.filaments;
    return nullptr;
}

// Keys a single object or part may override (the process settings shown in the object list).
const std::set<std::string>& object_level_keys()
{
    static const std::set<std::string> keys = [] {
        std::set<std::string> k;
        PrintObjectConfig     po;
        PrintRegionConfig     pr;
        for (const std::string& key : po.keys())
            k.insert(key);
        for (const std::string& key : pr.keys())
            k.insert(key);
        return k;
    }();
    return keys;
}

bool settable_type(ConfigOptionType type)
{
    switch (type) {
    case coFloat: case coFloats: case coInt: case coInts: case coPercent: case coPercents:
    case coFloatOrPercent: case coFloatsOrPercents: case coBool: case coBools: case coEnum: case coEnums:
        return true;
    default:
        return false;
    }
}

// Config text for a JSON value: numbers as written, booleans as 1/0, arrays comma-separated.
bool to_config_text(const json& v, std::string& out)
{
    if (v.is_boolean()) {
        out = v.get<bool>() ? "1" : "0";
        return true;
    }
    if (v.is_number_integer()) {
        out = std::to_string(v.get<long long>());
        return true;
    }
    if (v.is_number_float()) {
        out = v.dump();
        return true;
    }
    if (v.is_string()) {
        out = v.get<std::string>();
        return !out.empty();
    }
    if (v.is_array() && !v.empty()) {
        std::vector<std::string> parts;
        for (const json& e : v) {
            std::string s;
            if (e.is_array() || e.is_object() || !to_config_text(e, s))
                return false;
            parts.push_back(s);
        }
        out = boost::algorithm::join(parts, ",");
        return true;
    }
    return false;
}

bool in_range(const ConfigOption* opt, const ConfigOptionDef* def)
{
    switch (opt->type()) {
    case coInt: {
        const double v = double(opt->getInt());
        return v >= def->min && v <= def->max;
    }
    case coFloat: case coPercent: {
        const double v = opt->getFloat();
        return v >= def->min && v <= def->max;
    }
    default:
        return true;
    }
}

// ---------------------------------------------------------------------------------------------
// Plate problems
// ---------------------------------------------------------------------------------------------

json problems_for_plate(int plate_idx)
{
    json       out    = json::array();
    PartPlate* plate  = plates().get_plate(plate_idx);
    if (!plate)
        return out;
    const Model& model = plater()->model();

    // Objects partly outside the plate, from the 3D view's own check.
    std::set<int> outside;
    if (GLCanvas3D* canvas = plater()->get_view3D_canvas3D())
        for (const GLVolume* v : canvas->get_volumes().volumes) {
            if (!v || !v->is_outside)
                continue;
            const int obj = v->object_idx();
            const int inst = v->instance_idx();
            if (obj < 0 || obj >= int(model.objects.size()) || inst < 0)
                continue;
            if (plate->intersect_instance(obj, inst) || plate->contain_instance(obj, inst))
                outside.insert(obj);
        }
    for (int obj : outside)
        out.push_back({{"object_index", obj}, {"object_name", model.objects[obj]->name}, {"problem", "partly outside the plate"}});

    // Taller than the printer.
    const DynamicPrintConfig& printer = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    if (printer.has("printable_height")) {
        const double height = printer.opt_float("printable_height");
        for (size_t i = 0; i < model.objects.size(); ++i) {
            const ModelObject* obj = model.objects[i];
            for (size_t k = 0; k < obj->instances.size(); ++k) {
                if (!plate->contain_instance(int(i), int(k)) && !plate->intersect_instance(int(i), int(k)))
                    continue;
                const double top = obj->instance_bounding_box(k).max.z();
                if (top > height + 0.01) {
                    out.push_back({{"object_index", int(i)}, {"object_name", obj->name},
                                   {"problem", "taller than the printer"}, {"height_mm", std::round(top * 10.) / 10.},
                                   {"printable_height_mm", height}});
                    break;
                }
            }
        }
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Tools: plates and objects
// ---------------------------------------------------------------------------------------------

json tool_list_plates(const json&)
{
    PartPlateList& list = plates();
    json           out  = json::array();
    for (int i = 0; i < list.get_plate_count(); ++i) {
        PartPlate* p = list.get_plate(i);
        int inside = 0;
        for (size_t o = 0; o < plater()->model().objects.size(); ++o)
            if (object_plate(int(o)) == i)
                ++inside;
        const int touching = int(p->get_objects_on_this_plate().size());
        json      j        = {{"index", i}, {"objects", inside}, {"sliced", p->is_slice_result_valid()}};
        if (touching > inside)
            j["objects_over_edge"] = touching - inside;
        if (!p->get_plate_name().empty())
            j["name"] = p->get_plate_name();
        if (p->is_locked())
            j["locked"] = true;
        out.push_back(j);
    }
    int off_plate = 0;
    for (size_t i = 0; i < plater()->model().objects.size(); ++i)
        if (object_plate(int(i)) < 0)
            ++off_plate;
    json res = {{"plates", out}, {"current_plate_index", list.get_curr_plate_index()}};
    if (off_plate > 0)
        res["objects_on_no_plate"] = off_plate;
    if (jobs_busy())
        res["busy"] = "Bambu Studio is running a job (for example arranging). Positions may still change.";
    return res;
}

json tool_list_objects(const json& args)
{
    int  plate_filter = 0;
    bool filter       = arg_int(args, "plate_index", plate_filter);
    json out          = json::array();
    const Model& model = plater()->model();
    for (size_t i = 0; i < model.objects.size(); ++i) {
        if (filter && object_plate(int(i)) != plate_filter)
            continue;
        out.push_back(object_json(int(i)));
    }
    return {{"objects", out}, {"count", out.size()}, {"note", "plate_index -1 means the object is not fully on any plate."}};
}

json tool_select_plate(const json& args)
{
    std::string err;
    int         idx = 0;
    if (!arg_int(args, "plate_index", idx))
        return error("plate_index is required.");
    idx = resolve_plate(args, "plate_index", err);
    if (idx < 0)
        return error(err);
    plater()->select_plate(idx, false);
    return {{"current_plate_index", plates().get_curr_plate_index()}};
}

json tool_add_plate(const json&)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    PartPlateList& list   = plates();
    const int      before = list.get_plate_count();
    plater()->take_snapshot("Add plate (MCP)");
    list.add_plate();
    plater()->update();
    if (list.get_plate_count() == before)
        return error("Bambu Studio did not add a plate (the maximum number of plates may be reached).");
    return {{"plate_index", list.get_plate_count() - 1}, {"plates", list.get_plate_count()}};
}

json tool_delete_plate(const json& args)
{
    std::string err;
    int         idx = 0;
    if (!arg_int(args, "plate_index", idx))
        return error("plate_index is required.");
    idx = resolve_plate(args, "plate_index", err);
    if (idx < 0)
        return error(err);
    if (plates().get_plate_count() <= 1)
        return error("The last plate cannot be deleted.");
    if (jobs_busy())
        return error(BUSY_MSG);

    // Objects with an instance on this plate. Bambu Studio's own plate delete moves them to "no plate";
    // here they are deleted (delete_objects) or the call is refused, so nothing is left on no plate.
    Model&           model = plater()->model();
    std::vector<int> on_plate;
    json             spanning = json::array();
    for (int i = 0; i < int(model.objects.size()); ++i) {
        bool here = false, elsewhere = false;
        for (int k = 0; k < int(model.objects[i]->instances.size()); ++k)
            (plates().get_plate(idx)->contain_instance(i, k) ? here : elsewhere) = true;
        if (here) {
            on_plate.push_back(i);
            if (elsewhere) spanning.push_back(model.objects[i]->name);
        }
    }
    if (!spanning.empty())
        return {{"error", "Some objects on this plate also have instances on other plates. Move or delete them first."},
                {"objects", spanning}};
    if (!on_plate.empty() && !arg_bool(args, "delete_objects", false))
        return error("Plate " + std::to_string(idx) + " has " + std::to_string(on_plate.size()) +
                     " object(s), which would be deleted with it. Move them first, or pass delete_objects: true.");

    json deleted = json::array();
    {
        Plater::TakeSnapshot snapshot(plater(), "Delete plate (MCP)");
        for (auto it = on_plate.rbegin(); it != on_plate.rend(); ++it) {
            const std::string name = model.objects[*it]->name;
            if (!plater()->delete_object_from_model(size_t(*it)))
                return {{"error", "Bambu Studio did not delete object '" + name + "'; the plate was kept."}, {"objects_deleted", deleted}};
            deleted.push_back(name);
        }
        if (!plates().get_plate(idx)->get_objects_on_this_plate().empty())
            return {{"error", "Objects are still on the plate after deleting them; the plate was kept."}, {"objects_deleted", deleted}};
        plater()->delete_plate(idx);
    }
    json res = {{"deleted_plate", idx}, {"objects_deleted", deleted}, {"plates", plates().get_plate_count()}};
    if (!deleted.empty())
        res["note"] = "Object indexes have shifted; use the object ids from list_objects.";
    return res;
}

json tool_move_object(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    int target = 0;
    if (!arg_int(args, "plate_index", target))
        return error("plate_index is required.");
    target = resolve_plate(args, "plate_index", err);
    if (target < 0)
        return error(err);

    ModelObject* obj = plater()->model().objects[obj_idx];
    if (obj->instances.empty())
        return error("The object has no instances.");
    PartPlate*  plate  = plates().get_plate(target);
    const Vec3d center = plate->get_bounding_box().center();
    Vec3d       shift  = center - obj->instance_bounding_box(0).center();
    shift.z()          = 0.;

    plater()->take_snapshot("Move object to plate (MCP)");
    for (size_t k = 0; k < obj->instances.size(); ++k) {
        ModelInstance* inst = obj->instances[k];
        inst->set_offset(inst->get_offset() + shift);
        plates().notify_instance_update(obj_idx, int(k));
    }
    obj->invalidate_bounding_box();
    plater()->update();

    json res = {{"object", object_json(obj_idx)}};
    if (arg_bool(args, "arrange", true)) {
        plater()->select_plate(target, false);
        plater()->set_prepare_state(Job::PREPARE_STATE_MENU);
        plater()->arrange();
        res["arranging_plate"] = target;
        res["note"] = "Arranging runs in the background; list_plates shows 'busy' until it is done. Arranging can change object "
                      "indexes; refer to objects by id.";
    }
    return res;
}

json tool_delete_object(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    const std::string name = plater()->model().objects[obj_idx]->name;
    const long long   oid  = (long long) plater()->model().objects[obj_idx]->id().id;
    {
        Plater::TakeSnapshot snapshot(plater(), "Delete object (MCP)");
        if (!plater()->delete_object_from_model(size_t(obj_idx)))
            return error("Bambu Studio did not delete the object.");
    }
    return {{"deleted", {{"id", oid}, {"index", obj_idx}, {"name", name}}}, {"objects_left", plater()->model().objects.size()},
            {"note", "Object indexes after this one have shifted down by one."}};
}

json tool_arrange(const json& args)
{
    std::string scope = "all";
    arg_string(args, "scope", scope);
    if (scope != "all" && scope != "plate")
        return error("scope must be 'all' or 'plate'.");
    if (jobs_busy())
        return error(BUSY_MSG);
    if (scope == "plate") {
        std::string err;
        const int   idx = resolve_plate(args, "plate_index", err);
        if (idx < 0)
            return error(err);
        plater()->select_plate(idx, false);
        plater()->set_prepare_state(Job::PREPARE_STATE_MENU);
    } else {
        plater()->set_prepare_state(Job::PREPARE_STATE_DEFAULT);
    }
    plater()->arrange();
    return {{"status", "arranging"},
            {"scope", scope},
            {"note", scope == "all" ? "Arranges every unlocked object across the plates and adds plates when needed. "
                                      "It runs in the background; list_plates shows 'busy' until it is done."
                                    : "Arranges the objects on this plate. It runs in the background; list_plates shows 'busy' until it is done."}};
}

// ---------------------------------------------------------------------------------------------
// Tools: slice results and warnings
// ---------------------------------------------------------------------------------------------

std::string hms(double seconds)
{
    const long s = long(std::lround(seconds));
    char       buf[32];
    if (s >= 3600)
        snprintf(buf, sizeof(buf), "%ldh%02ldm%02lds", s / 3600, (s % 3600) / 60, s % 60);
    else
        snprintf(buf, sizeof(buf), "%ldm%02lds", s / 60, s % 60);
    return buf;
}

json tool_get_slice_result(const json& args)
{
    std::string err;
    const int   idx = resolve_plate(args, "plate_index", err);
    if (idx < 0)
        return error(err);
    PartPlate* plate = plates().get_plate(idx);
    const GCodeProcessorResult* result = plate->get_slice_result();
    if (!plate->is_slice_result_valid() || result == nullptr)
        return error("Plate " + std::to_string(idx) + " has no valid slice. Select it, call slice_project, and wait for get_slice_status.");

    const PrintEstimatedStatistics& stats = result->print_statistics;
    const auto& mode = stats.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)];

    auto grams = [&](size_t id, double volume) {
        const double density = id < result->filament_densities.size() ? result->filament_densities[id] : 1.24;
        return std::round(volume * density / 1000. * 100.) / 100.;
    };
    auto meters = [&](size_t id, double volume) {
        const double d = id < result->filament_diameters.size() ? result->filament_diameters[id] : 1.75;
        return std::round(volume / (M_PI * d * d / 4.) / 1000. * 100.) / 100.;
    };
    auto lookup = [](const std::map<size_t, double>& m, size_t id) {
        const auto it = m.find(id);
        return it == m.end() ? 0. : it->second;
    };

    json   filaments = json::array();
    double total_g   = 0.;
    for (const auto& [id, volume] : stats.total_volumes_per_extruder) {
        const double g = grams(id, volume);
        total_g += g;
        json f = {{"slot", id + 1}, {"grams", g}, {"meters", meters(id, volume)}};
        const double model = lookup(stats.model_volumes_per_extruder, id);
        const double support = lookup(stats.support_volumes_per_extruder, id);
        const double tower = lookup(stats.wipe_tower_volumes_per_extruder, id);
        const double flush = lookup(stats.flush_per_filament, id);
        if (model > 0) f["model_grams"] = grams(id, model);
        if (support > 0) f["support_grams"] = grams(id, support);
        if (tower > 0) f["prime_tower_grams"] = grams(id, tower);
        if (flush > 0) f["flush_grams"] = grams(id, flush);
        if (id < wxGetApp().preset_bundle->filament_presets.size())
            f["preset"] = wxGetApp().preset_bundle->filament_presets[id];
        filaments.push_back(f);
    }

    json by_feature = json::object();
    for (const auto& [role, use] : stats.used_filaments_per_role)
        if (use.second > 0.005)
            by_feature[ExtrusionEntity::role_to_string(role)] = std::round(use.second * 100.) / 100.;

    json res = {{"plate_index", idx},
                {"time", hms(mode.time)},
                {"time_s", std::lround(mode.time)},
                {"layers", mode.layers_times.size()},
                {"total_grams", std::round(total_g * 100.) / 100.},
                {"filaments", filaments},
                {"grams_by_feature", by_feature},
                {"filament_changes", stats.total_filament_changes}};
    if (mode.prepare_time > 0)
        res["prepare_time"] = hms(mode.prepare_time);
    const json warnings = slice_warnings(result);
    if (!warnings.empty())
        res["slice_warnings"] = warnings;
    const json notes = notification_texts();
    if (!notes.empty())
        res["notifications"] = notes;
    return res;
}

json tool_get_warnings(const json& args)
{
    std::string err;
    const int   idx = resolve_plate(args, "plate_index", err);
    if (idx < 0)
        return error(err);
    PartPlate* plate = plates().get_plate(idx);
    json       res   = {{"plate_index", idx}, {"notifications", notification_texts()}, {"plate_problems", problems_for_plate(idx)}};
    if (plate->is_slice_result_valid())
        res["slice_warnings"] = slice_warnings(plate->get_slice_result());
    else
        res["note"] = "The plate has no valid slice, so slice warnings are not included. Notifications reflect the plate shown in Bambu Studio.";
    return res;
}

// ---------------------------------------------------------------------------------------------
// Tools: presets
// ---------------------------------------------------------------------------------------------

// Bambu Studio marks a preset compatible while a project has it selected, even when it names other printers, so check
// its compatible_printers / condition against the selected printer directly as well.
bool compatible_now(const PresetCollection& coll, const Preset& p, const Preset* printer = nullptr)
{
    if (!printer && !p.is_compatible)
        return false;
    if (p.type != Preset::TYPE_PRINT && p.type != Preset::TYPE_FILAMENT)
        return true;
    const PresetBundle& bundle = *wxGetApp().preset_bundle;
    const Preset&       pr     = printer ? *printer : bundle.printers.get_edited_preset();
    // An explicit printer list must name the printer or the system preset it is based on.
    if (const auto* cp = p.config.option<ConfigOptionStrings>("compatible_printers"); cp && !cp->values.empty() && !p.is_default) {
        const auto& v     = cp->values;
        const auto  named = [&v](const std::string& n) { return !n.empty() && std::find(v.begin(), v.end(), n) != v.end(); };
        const Preset* parent = bundle.printers.get_preset_parent(pr);
        if (!named(pr.name) && !named(pr.inherits()) && !(parent && named(parent->name)))
            return false;
    }
    return is_compatible_with_printer(coll.get_preset_with_vendor_profile(p), bundle.printers.get_preset_with_vendor_profile(pr));
}

json tool_list_presets(const json& args)
{
    std::string type, query;
    if (!arg_string(args, "type", type))
        return error("type is required: 'printer', 'process' or 'filament'.");
    arg_string(args, "query", query);
    const bool include_incompatible = arg_bool(args, "include_incompatible", false);
    int        limit                = 100;
    arg_int(args, "limit", limit);
    limit = std::clamp(limit, 1, 500);

    PresetBundle&     bundle = *wxGetApp().preset_bundle;
    PresetCollection* coll   = collection(bundle, type);
    if (!coll)
        return error("type must be 'printer', 'process' or 'filament'.");

    std::vector<std::string> words;
    boost::split(words, boost::algorithm::to_lower_copy(query), boost::is_space(), boost::token_compress_on);
    words.erase(std::remove(words.begin(), words.end(), std::string()), words.end());

    json out     = json::array();
    int  matched = 0;
    for (const Preset& p : coll->get_presets()) {
        if (p.is_default || !p.is_visible)
            continue;
        const bool compatible = compatible_now(*coll, p);
        if (!include_incompatible && !compatible)
            continue;
        const std::string lname = boost::algorithm::to_lower_copy(p.name);
        bool              ok    = true;
        for (const std::string& w : words)
            if (lname.find(w) == std::string::npos) {
                ok = false;
                break;
            }
        if (!ok)
            continue;
        ++matched;
        if (int(out.size()) >= limit)
            continue;
        json j = {{"name", p.name}, {"kind", p.is_system ? "system" : p.is_project_embedded ? "project" : "user"}};
        if (type == "filament" && p.config.has("filament_type"))
            j["filament_type"] = p.config.opt_string("filament_type", 0u);
        if (!compatible) {
            j["compatible"] = false;
            // Why: the printers it is limited to, or its condition, against the selected printer.
            if (const auto* cp = p.config.option<ConfigOptionStrings>("compatible_printers"); cp && !cp->values.empty())
                j["compatible_printers"] = cp->values;
            if (p.config.has("compatible_printers_condition") && !p.config.opt_string("compatible_printers_condition").empty())
                j["compatible_printers_condition"] = p.config.opt_string("compatible_printers_condition");
            if (!p.inherits().empty())
                j["inherits"] = p.inherits();
        }
        out.push_back(j);
    }
    json res = {{"type", type}, {"presets", out}, {"matched", matched}, {"selected", preset_names(bundle)}};
    if (matched > int(out.size()))
        res["note"] = "Only the first " + std::to_string(out.size()) + " are listed. Narrow it down with query.";
    return res;
}

// Puts a filament preset in a slot the way the sidebar's own filament box does: on a single-filament
// plate the Filament tab's selection is the slot's preset (selecting only the slot gets undone by the
// next sync), on a multi-filament plate the slot box and the plater config are refreshed.
bool apply_filament_slot(size_t idx, const std::string& name)
{
    PresetBundle&     bundle = *wxGetApp().preset_bundle;
    const std::string old    = bundle.filament_presets[idx];
    bundle.set_filament_preset(idx, name);
    if (!plater()->on_filament_change(idx)) {
        bundle.set_filament_preset(idx, old);
        plater()->on_filament_change(idx);
        return false;
    }
    if (plater()->sidebar().is_multifilament()) {
        plater()->sidebar().update_presets(Preset::TYPE_FILAMENT);
        plater()->on_config_change(bundle.full_config());
    } else if (Tab* tab = wxGetApp().get_tab(Preset::TYPE_FILAMENT)) {
        tab->select_preset(name);
    }
    return bundle.filament_presets[idx] == name;
}

json tool_select_preset(const json& args)
{
    std::string type, name;
    if (!arg_string(args, "type", type) || !arg_string(args, "name", name))
        return error("type and name are required.");
    PresetBundle&     bundle = *wxGetApp().preset_bundle;
    PresetCollection* coll   = collection(bundle, type);
    if (!coll)
        return error("type must be 'printer', 'process' or 'filament'.");
    const Preset* preset = coll->find_preset(name, false);
    if (!preset || preset->name != name)
        return error("No " + type + " preset is named exactly '" + name + "'. Use list_presets to find the name.");
    if (!preset->is_compatible && type != "printer")
        return error("'" + name + "' is not compatible with the selected printer.");

    const json before = preset_names(bundle);
    if (type == "filament") {
        int slot = 1;
        arg_int(args, "filament_slot", slot);
        if (slot < 1 || slot > int(bundle.filament_presets.size()))
            return error("filament_slot must be 1 to " + std::to_string(bundle.filament_presets.size()) + ".");
        const size_t      idx = size_t(slot - 1);
        const std::string old = bundle.filament_presets[idx];
        if (!apply_filament_slot(idx, name))
            return error("Bambu Studio refused the filament for slot " + std::to_string(slot) + "; it is '" +
                         bundle.filament_presets[idx] + "'.");
    } else {
        Tab* tab = wxGetApp().get_tab(type == "printer" ? Preset::TYPE_PRINTER : Preset::TYPE_PRINT);
        if (!tab)
            return error("The settings tab for this preset type is not available.");
        tab->select_preset(name);
    }

    const json after = preset_names(bundle);
    json       res   = {{"selected", after}};
    // Confirm what actually took effect, and what else changed with it.
    bool took = false;
    if (type == "filament") {
        int slot = 1;
        arg_int(args, "filament_slot", slot);
        took = bundle.filament_presets[size_t(slot - 1)] == name;
    } else {
        took = coll->get_selected_preset().name == name;
    }
    if (!took)
        res["error"] = "The preset did not take effect. A dialog may have been declined; see dialogs_answered_no.";
    json also = json::object();
    if (before["printer"] != after["printer"] && type != "printer")
        also["printer"] = after["printer"];
    if (before["process"] != after["process"] && type != "process")
        also["process"] = after["process"];
    if (before["filaments"] != after["filaments"] && type != "filament")
        also["filaments"] = after["filaments"];
    if (!also.empty())
        res["also_changed"] = also;
    return res;
}

// ---------------------------------------------------------------------------------------------
// Tools: per-object settings
// ---------------------------------------------------------------------------------------------

json part_json(const ModelObject* obj, size_t i, int inst = 0);

int volume_index_of_ptr(const ModelObject* obj, const ModelVolume* v)
{
    for (size_t i = 0; i < obj->volumes.size(); ++i)
        if (obj->volumes[i] == v)
            return int(i);
    return 0;
}

ModelConfig* target_config(ModelObject* obj, const json& args, ModelVolume*& volume, std::string& err)
{
    volume = nullptr;
    int vol_idx = -1;
    if (arg_int(args, "volume_index", vol_idx)) {
        if (vol_idx < 0 || vol_idx >= int(obj->volumes.size())) {
            err = "volume_index must be 0 to " + std::to_string(int(obj->volumes.size()) - 1) + ".";
            return nullptr;
        }
        volume = obj->volumes[vol_idx];
        return &volume->config;
    }
    return &obj->config;
}

json tool_get_object_settings(const json& args)
{
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    ModelObject* obj    = plater()->model().objects[obj_idx];
    ModelVolume* volume = nullptr;
    ModelConfig* cfg    = target_config(obj, args, volume, err);
    if (!cfg)
        return error(err);

    const DynamicPrintConfig& global = wxGetApp().preset_bundle->prints.get_edited_preset().config;
    json overrides = json::array();
    for (const std::string& key : cfg->get().keys()) {
        json j = {{"key", key}, {"value", cfg->get().opt_serialize(key)}};
        if (global.has(key))
            j["process_value"] = global.opt_serialize(key);
        overrides.push_back(j);
    }
    json res = {{"object", object_json(obj_idx)}, {"overrides", overrides}};
    if (volume)
        res["part"] = part_json(obj, size_t(volume_index_of_ptr(obj, volume)));
    else {
        json parts = json::array();
        for (size_t i = 0; i < obj->volumes.size(); ++i)
            parts.push_back(part_json(obj, i));
        res["parts"] = parts;
    }
    return res;
}

// Checks and stages settings for one object or part: keys must be per-object keys of a settable
// type with a valid, in-range value. Rejected keys go to errors with the reason.
void stage_params(DynamicPrintConfig& staged, const json& params, json& applied, json& errors)
{
    for (auto it = params.begin(); it != params.end(); ++it) {
        const std::string& key = it.key();
        if (!object_level_keys().count(key)) {
            errors[key] = "not a setting a single object or part can override";
            continue;
        }
        const ConfigOptionDef* def = print_config_def.get(key);
        if (!def || !settable_type(def->type)) {
            errors[key] = "this kind of setting cannot be changed over MCP";
            continue;
        }
        std::string text;
        if (!to_config_text(it.value(), text)) {
            errors[key] = "value must be a number, true/false, an enum name or an array of those";
            continue;
        }
        if ((def->type == coInt || def->type == coInts) && !it.value().is_boolean()) {
            bool whole = true;
            auto check = [&whole](const json& v) {
                if (v.is_number_float()) {
                    const double d = v.get<double>();
                    whole = whole && d == std::floor(d);
                } else if (v.is_string()) {
                    whole = whole && v.get<std::string>().find_first_of(".eE") == std::string::npos;
                }
            };
            if (it.value().is_array())
                for (const json& e : it.value()) check(e);
            else
                check(it.value());
            if (!whole) {
                errors[key] = "expects a whole number";
                continue;
            }
        }
        DynamicPrintConfig probe;
        try {
            probe.set_deserialize_strict(key, text);
        } catch (const std::exception&) {
            std::string allowed;
            if (def->type == coEnum || def->type == coEnums)
                allowed = " Allowed: " + boost::algorithm::join(def->enum_values, ", ") + ".";
            errors[key] = "invalid value '" + text.substr(0, 64) + "'." + allowed;
            continue;
        }
        bool ok_range = false;
        try {
            ok_range = in_range(probe.option(key), def);
        } catch (const std::exception& e) {
            errors[key] = std::string("could not check the value: ") + e.what();
            continue;
        }
        if (!ok_range) {
            errors[key] = "out of range (" + std::to_string(def->min) + " to " + std::to_string(def->max) + ")";
            continue;
        }
        staged.set_key_value(key, probe.option(key)->clone());
        applied[key] = staged.opt_serialize(key);
    }
}

json tool_set_object_settings(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    ModelObject* obj    = plater()->model().objects[obj_idx];
    ModelVolume* volume = nullptr;
    ModelConfig* cfg    = target_config(obj, args, volume, err);
    if (!cfg)
        return error(err);

    const auto params_it = args.find("params");
    const auto remove_it = args.find("remove");
    const bool has_params = params_it != args.end() && params_it->is_object() && !params_it->empty();
    const bool has_remove = remove_it != args.end() && remove_it->is_array() && !remove_it->empty();
    if (!has_params && !has_remove)
        return error("Give params (settings to set) or remove (keys to go back to the process value).");

    DynamicPrintConfig staged = cfg->get();
    json               errors = json::object();
    json               applied = json::object();
    if (has_params) {
        stage_params(staged, *params_it, applied, errors);
    }
    json removed = json::array();
    if (has_remove)
        for (const json& k : *remove_it)
            if (k.is_string() && staged.erase(k.get<std::string>()))
                removed.push_back(k);

    if (applied.empty() && removed.empty())
        return {{"error", "Nothing was changed."}, {"errors", errors}};

    plater()->take_snapshot("Object settings (MCP)");
    cfg->assign_config(std::move(staged));
    ObjectVolumeID ov;
    ov.object = obj;
    ov.volume = volume;
    wxGetApp().obj_list()->object_config_options_changed(ov);
    plater()->changed_object(obj_idx);

    json res = {{"object", object_json(obj_idx)}};
    if (!applied.empty()) res["applied"] = applied;
    if (!removed.empty()) res["removed"] = removed;
    if (!errors.empty()) res["errors"] = errors;
    return res;
}

// ---------------------------------------------------------------------------------------------
// Tools: project, export and images
// ---------------------------------------------------------------------------------------------

// Printer, process and filament preset names a .3mf project asks for (Metadata/project_settings.config).
json project_presets_in_3mf(const fs::path& path)
{
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!open_zip_reader(&zip, u8(path)))
        return json();
    size_t size = 0;
    void*  data = mz_zip_reader_extract_file_to_heap(&zip, "Metadata/project_settings.config", &size, 0);
    close_zip_reader(&zip);
    if (!data)
        return json();
    json cfg = json::parse(static_cast<const char*>(data), static_cast<const char*>(data) + size, nullptr, false);
    mz_free(data);
    if (!cfg.is_object())
        return json();
    json out = json::object();
    if (cfg.contains("printer_settings_id")) out["printer"] = cfg["printer_settings_id"];
    if (cfg.contains("print_settings_id")) out["process"] = cfg["print_settings_id"];
    if (cfg.contains("filament_settings_id") && cfg["filament_settings_id"].is_array()) out["filaments"] = cfg["filament_settings_id"];
    return out;
}

json tool_open_project(const json& args)
{
    std::string raw;
    if (!arg_string(args, "file_path", raw) || raw.empty() || is_network_path(raw))
        return error("file_path must be an absolute path to a .3mf on a local drive.");
    const fs::path path(boost::nowide::widen(raw));
    boost::system::error_code ec;
    if (!path.is_absolute() || lower_extension(path) == ".gcode.3mf" || lower_extension(path) != ".3mf")
        return error("file_path must be an absolute path to a .3mf project (not .gcode.3mf).");
    if (!fs::is_regular_file(path, ec))
        return error("The file does not exist.");

    Plater*    p             = plater();
    const bool project_dirty = !p->model().objects.empty() && p->is_project_dirty();
    const bool preset_dirty  = wxGetApp().has_current_preset_changes();
    if ((project_dirty || preset_dirty) && !arg_bool(args, "discard_unsaved", false)) {
        std::vector<std::string> what;
        if (project_dirty) what.push_back("the project");
        if (preset_dirty) what.push_back("the presets");
        return error("There are unsaved changes in " + boost::algorithm::join(what, " and ") +
                     ". Save them (save_project), or pass discard_unsaved: true after the user agrees to lose them.");
    }
    if (project_dirty || preset_dirty) {
        PresetBundle& bundle = *wxGetApp().preset_bundle;
        bundle.prints.discard_current_changes();
        bundle.filaments.discard_current_changes();
        bundle.printers.discard_current_changes();
        p->new_project(true, true);
    }

    const json requested = project_presets_in_3mf(path);
    const int  ret       = p->load_project(wxString::FromUTF8(raw.c_str()));
    if (ret == wxID_CANCEL)
        return error("Bambu Studio did not open the project. See dialogs_answered_no for the reason it gave, if any.");

    const json selected = preset_names(*wxGetApp().preset_bundle);
    json res = {{"opened", raw}, {"plates", plates().get_plate_count()}, {"objects", p->model().objects.size()},
                {"selected", selected}};
    // Presets the project asked for that Bambu Studio could not use (missing, or not compatible
    // with the printer) and replaced with another one.
    json replaced = json::array(), from_file = json::array();
    auto check = [&replaced, &from_file](const std::string& what, const json& want, const std::string& got) {
        if (!want.is_string() || want.get<std::string>().empty() || want.get<std::string>() == got)
            return;
        const std::string& w = want.get_ref<const std::string&>();
        // "Name(project.3mf)" is the project's own embedded copy of that preset, not a different one.
        if (got.size() > w.size() && got.compare(0, w.size(), w) == 0 && got[w.size()] == '(')
            from_file.push_back({{"preset", what}, {"name", w}, {"selected", got}});
        else
            replaced.push_back({{"preset", what}, {"in_project", want}, {"selected", got}});
    };
    if (requested.is_object()) {
        check("printer", requested.value("printer", json()), selected["printer"].get<std::string>());
        check("process", requested.value("process", json()), selected["process"].get<std::string>());
        const json fil = requested.value("filaments", json::array());
        for (size_t i = 0; i < fil.size() && i < selected["filaments"].size(); ++i)
            check("filament slot " + std::to_string(i + 1), fil[i], selected["filaments"][i]["preset"].get<std::string>());
    }
    // Selected presets Bambu Studio itself marks as not compatible with the selected printer.
    json incompatible = json::array();
    {
        PresetBundle& bundle = *wxGetApp().preset_bundle;
        // By name: right after loading, the edited printer and the stored compatible flags may not be updated yet.
        const Preset* printer = bundle.printers.find_preset(selected["printer"].get<std::string>(), false, true);
        auto flag = [&incompatible, printer](const std::string& what, const PresetCollection& coll, const Preset* pr) {
            if (pr && !compatible_now(coll, *pr, printer)) {
                json j = {{"preset", what}, {"name", pr->name}};
                if (const auto* cp = pr->config.option<ConfigOptionStrings>("compatible_printers"); cp && !cp->values.empty())
                    j["compatible_printers"] = cp->values;
                incompatible.push_back(j);
            }
        };
        // real = true: for the selected preset find_preset otherwise returns the edited copy, which now holds the
        // project's config (for filaments without compatible_printers), not the installed preset's.
        flag("process", bundle.prints, bundle.prints.find_preset(selected["process"].get<std::string>(), false, true));
        for (size_t i = 0; i < selected["filaments"].size(); ++i)
            flag("filament slot " + std::to_string(i + 1), bundle.filaments,
                 bundle.filaments.find_preset(selected["filaments"][i]["preset"].get<std::string>(), false, true));
        // Embedded copies: the project's config often has no printer list (filaments never do), so check the installed
        // preset of the same name when there is one, and say when there is nothing to check against.
        for (json& e : from_file) {
            const std::string what = e["preset"].get<std::string>();
            if (what == "printer" ||
                std::any_of(incompatible.begin(), incompatible.end(), [&what](const json& j) { return j["preset"] == what; }))
                continue;
            PresetCollection& coll = what == "process" ? (PresetCollection&) bundle.prints : (PresetCollection&) bundle.filaments;
            const Preset* copy = coll.find_preset(e["selected"].get<std::string>(), false, true);
            const Preset* base = coll.find_preset(e["name"].get<std::string>(), false, true);
            const auto*   list = copy ? copy->config.option<ConfigOptionStrings>("compatible_printers") : nullptr;
            if (base && !compatible_now(coll, *base, printer)) {
                json j = {{"preset", what}, {"name", copy ? copy->name : e["selected"].get<std::string>()}, {"checked_against", base->name}};
                if (const auto* cp = base->config.option<ConfigOptionStrings>("compatible_printers"); cp && !cp->values.empty())
                    j["compatible_printers"] = cp->values;
                incompatible.push_back(j);
            } else if (!base && !(list && !list->values.empty()))
                e["compatibility"] = "unknown: the copy names no printers and no installed preset has this name";
        }
    }
    json warnings = json::array();
    if (!replaced.empty()) {
        res["replaced_presets"] = replaced;
        warnings.push_back("Some presets the project asked for are not installed and were replaced by others. Check them before "
                           "slicing (select_preset).");
    }
    if (!from_file.empty()) {
        res["presets_from_project_file"] = from_file;
        warnings.push_back("Some presets are not installed and were loaded from the project file's own copy (shown with the file "
                           "name in brackets).");
    }
    if (!incompatible.empty()) {
        res["incompatible_presets"] = incompatible;
        warnings.push_back("Some selected presets are not compatible with the selected printer (see compatible_printers). Slicing "
                           "with them may give wrong results; pick a compatible preset with list_presets/select_preset.");
    }
    if (!warnings.empty())
        res["warnings"] = warnings;
    int off_plate = 0;
    for (size_t i = 0; i < p->model().objects.size(); ++i)
        if (object_plate(int(i)) < 0)
            ++off_plate;
    if (off_plate > 0)
        res["objects_on_no_plate"] = off_plate;
    return res;
}

json tool_save_project(const json& args)
{
    Plater*     p = plater();
    std::string raw;
    fs::path    path;
    std::string err;
    const bool  as_copy = arg_bool(args, "copy", false);
    if (arg_string(args, "file_path", raw)) {
        if (!output_path(raw, {".3mf"}, arg_bool(args, "overwrite", false), path, err))
            return error(err);
    } else {
        const wxString current = p->get_project_filename(".3mf");
        if (current.empty())
            return error("The project has not been saved yet. Give file_path.");
        path = fs::path(current.ToStdWstring());
    }

    if (p->export_3mf(path, SaveStrategy::SplitModel | SaveStrategy::ShareMesh) < 0)
        return error("Saving failed. Check that the folder is writable and the file is not open elsewhere.");
    if (!as_copy) {
        // Same steps as Plater::save_project() after writing the file.
        p->set_project_filename(wxString(path.wstring()));
        p->up_to_date(true, false);
        p->up_to_date(true, true);
        wxGetApp().update_saved_preset_from_current_preset();
        p->reset_project_dirty_after_save();
    }
    json res = {{"saved", u8(path)}, {"as_copy", as_copy}};
    if (p->model().objects.empty())
        res["note"] = "The project has no objects; the file holds the printer, process and filament slots only.";
    return res;
}

json tool_export_gcode(const json& args)
{
    std::string err;
    const int   idx = resolve_plate(args, "plate_index", err);
    if (idx < 0)
        return error(err);
    std::string raw;
    if (!arg_string(args, "file_path", raw))
        return error("file_path is required (.gcode or .gcode.3mf).");
    fs::path path;
    if (!output_path(raw, {".gcode", ".gcode.3mf"}, arg_bool(args, "overwrite", false), path, err))
        return error(err);
    PartPlate* plate = plates().get_plate(idx);
    if (!plate->is_slice_result_valid())
        return error("Plate " + std::to_string(idx) + " has no valid slice. Slice it first.");

    if (lower_extension(path) == ".gcode") {
        const fs::path tmp(boost::nowide::widen(plate->get_tmp_gcode_path()));
        boost::system::error_code ec;
        if (!fs::is_regular_file(tmp, ec))
            return error("Bambu Studio's G-code for this plate was not found. Slice it again.");
        fs::copy_file(tmp, path, fs::copy_option::overwrite_if_exists, ec);
        if (ec)
            return error("Copying the G-code failed: " + ec.message());
    } else {
        if (plater()->export_3mf(path, SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::WithGcode | SaveStrategy::SkipModel, idx) < 0)
            return error("Writing the .gcode.3mf failed.");
    }
    boost::system::error_code ec;
    return {{"exported", u8(path)}, {"plate_index", idx}, {"bytes", fs::file_size(path, ec)}};
}

json tool_render_plate(const json& args)
{
    std::string err;
    const int   idx = resolve_plate(args, "plate_index", err);
    if (idx < 0)
        return error(err);
    std::string view = "iso";
    arg_string(args, "view", view);
    static const std::map<std::string, Camera::ViewAngleType> views = {
        {"iso", Camera::ViewAngleType::Iso},       {"top", Camera::ViewAngleType::Top},   {"front", Camera::ViewAngleType::Front},
        {"rear", Camera::ViewAngleType::Rear},     {"left", Camera::ViewAngleType::Left}, {"right", Camera::ViewAngleType::Right},
        {"bottom", Camera::ViewAngleType::Bottom}, {"top_front", Camera::ViewAngleType::Top_Front}};
    const auto v = views.find(view);
    if (v == views.end())
        return error("view must be iso, top, front, rear, left, right, bottom or top_front.");
    int size = 512;
    arg_int(args, "size", size);
    size = std::clamp(size, 128, 1024);

    GLCanvas3D* canvas = plater()->get_view3D_canvas3D();
    if (!canvas)
        return error("The 3D view is not available.");
    ThumbnailData    data;
    ThumbnailsParams params{{}, false, true, true, true, idx};
    canvas->render_thumbnail(data, unsigned(size), unsigned(size), params, Camera::EType::Ortho, v->second);
    if (!data.is_valid())
        return error("Rendering failed.");

    size_t png_size = 0;
    void*  png      = tdefl_write_image_to_png_file_in_memory_ex(data.pixels.data(), int(data.width), int(data.height), 4, &png_size, MZ_DEFAULT_LEVEL, 1);
    if (!png)
        return error("Encoding the image failed.");
    std::string bytes(static_cast<const char*>(png), png_size);
    mz_free(png);

    json res = {{"plate_index", idx}, {"view", view}, {"size", size}};
    std::string raw;
    if (arg_string(args, "file_path", raw)) {
        fs::path path;
        if (!output_path(raw, {".png"}, arg_bool(args, "overwrite", false), path, err))
            return error(err);
        boost::nowide::ofstream f(u8(path).c_str(), std::ios::binary);
        f.write(bytes.data(), std::streamsize(bytes.size()));
        if (!f)
            return error("Writing the image failed.");
        res["saved"] = u8(path);
    } else {
        std::string encoded;
        encoded.resize(boost::beast::detail::base64::encoded_size(bytes.size()));
        encoded.resize(boost::beast::detail::base64::encode(&encoded[0], bytes.data(), bytes.size()));
        res[IMAGE_KEY] = encoded;
    }
    return res;
}

// ---------------------------------------------------------------------------------------------
// Tools: parts, modifiers and holes
// ---------------------------------------------------------------------------------------------

// Positions and sizes are in plate (world) millimetres, as Bambu Studio shows them; parts are
// placed relative to the object's first instance.

bool arg_vec3(const json& args, const char* key, Vec3d& out)
{
    const auto it = args.find(key);
    if (it == args.end() || it->is_null())
        return false;
    if (!it->is_array() || it->size() != 3)
        throw std::invalid_argument(std::string("'") + key + "' must be an array of 3 numbers [x, y, z]");
    for (int i = 0; i < 3; ++i) {
        if (!(*it)[i].is_number())
            throw std::invalid_argument(std::string("'") + key + "' must be an array of 3 numbers [x, y, z]");
        out[i] = (*it)[i].get<double>();
    }
    return true;
}

bool arg_number(const json& args, const char* key, double& out)
{
    const auto it = args.find(key);
    if (it == args.end() || it->is_null())
        return false;
    if (!it->is_number())
        throw std::invalid_argument(std::string("'") + key + "' must be a number");
    out = it->get<double>();
    return true;
}

// Direction from "down", "up", "+x", "-x", "+y", "-y", "+z", "-z" or a vector [x, y, z].
bool arg_direction(const json& args, const char* key, Vec3d& out)
{
    const auto it = args.find(key);
    if (it == args.end() || it->is_null())
        return false;
    if (it->is_string()) {
        static const std::map<std::string, Vec3d> names = {
            {"down", -Vec3d::UnitZ()}, {"up", Vec3d::UnitZ()},  {"-z", -Vec3d::UnitZ()}, {"+z", Vec3d::UnitZ()},
            {"-x", -Vec3d::UnitX()},   {"+x", Vec3d::UnitX()},  {"-y", -Vec3d::UnitY()}, {"+y", Vec3d::UnitY()}};
        const auto n = names.find(it->get<std::string>());
        if (n == names.end())
            throw std::invalid_argument(std::string("'") + key + "' must be down, up, +x, -x, +y, -y, +z, -z or [x, y, z]");
        out = n->second;
        return true;
    }
    if (!arg_vec3(args, key, out) || out.norm() < 1e-9)
        throw std::invalid_argument(std::string("'") + key + "' must not be a zero vector");
    out.normalize();
    return true;
}

double round2(double v) { return std::round(v * 100.) / 100.; }
json   vec_json(const Vec3d& v) { return json::array({round2(v.x()), round2(v.y()), round2(v.z())}); }

// "2.5", "10", "0.75": at most 2 decimals, no trailing zeros.
std::string mm(double v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", round2(v));
    std::string s = buf;
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s == "-0" ? "0" : s;
}

// A cone cut off at height h: radius r0 at z = 0, r1 at z = h.
TriangleMesh frustum(double r0, double r1, double h)
{
    indexed_triangle_set its = its_make_cylinder(r0, h, 2. * PI / 96.);
    const float k = float(r1 / r0);
    for (stl_vertex& v : its.vertices)
        if (v.z() > float(h) * 0.5f) {
            v.x() *= k;
            v.y() *= k;
        }
    return TriangleMesh(std::move(its));
}


const Transform3d& instance_matrix(const ModelObject* obj, int inst = 0) { return obj->instances[size_t(inst)]->get_matrix(); }

// The instance whose bounding box contains `p` (with a 1 mm margin), or the first instance.
int instance_at(const ModelObject* obj, const Vec3d& p)
{
    for (size_t k = 0; k < obj->instances.size(); ++k) {
        BoundingBoxf3 bb = obj->instance_bounding_box(k);
        bb.min -= Vec3d::Ones();
        bb.max += Vec3d::Ones();
        if (bb.contains(p))
            return int(k);
    }
    return 0;
}

// Volumes in their current order, to tell whether adding or retyping a part renumbered others.
std::vector<const ModelVolume*> volume_order(const ModelObject* obj) { return {obj->volumes.begin(), obj->volumes.end()}; }

bool others_renumbered(const ModelObject* obj, const std::vector<const ModelVolume*>& before)
{
    for (size_t i = 0; i < before.size(); ++i)
        if (i >= obj->volumes.size() || obj->volumes[i] != before[i])
            return true;
    return false;
}

// Part position and size on plate, as placed on instance `inst`.
json part_json(const ModelObject* obj, size_t i, int inst)
{
    const ModelVolume*  v  = obj->volumes[i];
    const BoundingBoxf3 bb = v->mesh().transformed_bounding_box(instance_matrix(obj, inst) * v->get_matrix());
    json p = {{"index", i}, {"name", v->name}, {"type", volume_type(v->type())},
              {"center_mm", vec_json(bb.center())}, {"size_mm", vec_json(bb.size())}};
    if (obj->instances.size() > 1)
        p["on_instance"] = inst;
    if (!v->config.get().keys().empty())
        p["setting_overrides"] = v->config.get().keys().size();
    if (v->is_model_part() || v->is_modifier()) {
        const ConfigOption* e = v->config.option("extruder");
        p["filament"] = e && e->getInt() > 0 ? e->getInt() : 0; // 0: follows the object's filament
    }
    return p;
}

int volume_index_of(const ModelObject* obj, const ModelVolume* v)
{
    for (size_t i = 0; i < obj->volumes.size(); ++i)
        if (obj->volumes[i] == v)
            return int(i);
    return -1;
}

bool parse_part_type(const std::string& s, ModelVolumeType& out)
{
    static const std::map<std::string, ModelVolumeType> names = {
        {"part", ModelVolumeType::MODEL_PART},           {"modifier", ModelVolumeType::PARAMETER_MODIFIER},
        {"support_blocker", ModelVolumeType::SUPPORT_BLOCKER}, {"support_enforcer", ModelVolumeType::SUPPORT_ENFORCER},
        {"negative_volume", ModelVolumeType::NEGATIVE_VOLUME}};
    const auto it = names.find(s);
    if (it == names.end())
        return false;
    out = it->second;
    return true;
}

// Hits of the line through `point` along `dir` with the object's solid parts, in order along dir.
struct RayHit
{
    double t;
    Vec3d  pos;
    Vec3d  normal;
    bool   enters;
    int    volume = -1;
};

std::vector<RayHit> cast_line(const ModelObject* obj, const Vec3d& point, const Vec3d& dir, int inst = 0)
{
    const BoundingBoxf3 bb     = obj->instance_bounding_box(size_t(inst));
    const double        reach  = bb.size().norm() + 10.;
    const Vec3d         origin = point - dir * reach;
    std::vector<RayHit> hits;
    for (const ModelVolume* v : obj->volumes) {
        if (!v->is_model_part())
            continue;
        const Transform3d           m   = instance_matrix(obj, inst) * v->get_matrix();
        const indexed_triangle_set& its = v->mesh().its;
        // A mirroring transform turns the triangles' winding around; flip normals back.
        const double flip = m.linear().determinant() < 0. ? -1. : 1.;
        for (const stl_triangle_vertex_indices& f : its.indices) {
            const Vec3d a = m * its.vertices[f[0]].cast<double>();
            const Vec3d b = m * its.vertices[f[1]].cast<double>();
            const Vec3d c = m * its.vertices[f[2]].cast<double>();
            const Vec3d e1 = b - a, e2 = c - a;
            const Vec3d p  = dir.cross(e2);
            const double det = e1.dot(p);
            if (std::abs(det) < 1e-12)
                continue;
            const Vec3d  s = origin - a;
            const double u = s.dot(p) / det;
            if (u < 0. || u > 1.)
                continue;
            const Vec3d  q = s.cross(e1);
            const double w = dir.dot(q) / det;
            if (w < 0. || u + w > 1.)
                continue;
            const double t = e2.dot(q) / det;
            if (t <= 0.)
                continue;
            Vec3d n = flip * e1.cross(e2);
            if (n.norm() < 1e-12)
                continue;
            n.normalize();
            hits.push_back({t - reach, origin + dir * t, n, n.dot(dir) < 0., volume_index_of_ptr(obj, v)});
        }
    }
    std::sort(hits.begin(), hits.end(), [](const RayHit& l, const RayHit& r) { return l.t < r.t; });
    // Drop duplicates where the line crosses a shared triangle edge.
    std::vector<RayHit> out;
    for (const RayHit& h : hits)
        if (out.empty() || std::abs(h.t - out.back().t) > 1e-4 || h.enters != out.back().enters)
            out.push_back(h);
    return out;
}

// True when the line through p along dir runs through solid from the surface (within 1 mm of p)
// to at least `depth` below it.
// A line that is already inside solid at the surface (material beside the hole rises above it)
// counts as solid too.
bool solid_along(const ModelObject* obj, const Vec3d& p, const Vec3d& dir, double depth, int inst = 0)
{
    const std::vector<RayHit> hits = cast_line(obj, p, dir, inst);
    for (size_t i = 0; i < hits.size(); ++i) {
        if (!hits[i].enters || hits[i].t > 1.0)
            continue;
        size_t j = i + 1;
        while (j < hits.size() && hits[j].enters) ++j;
        if (j == hits.size())
            return false;
        if (hits[j].t >= depth - 0.01)
            return true;
        i = j;
    }
    return false;
}

// Adds `mesh` (already centred on the origin, in mm) to the object as `type`, with its world
// pose given by `world` (rotation and translation). Returns the new volume (not yet re-sorted).
ModelVolume* add_world_volume(ModelObject* obj, TriangleMesh&& mesh, ModelVolumeType type, const Transform3d& world, const std::string& name, int inst = 0)
{
    ModelVolume* v = obj->add_volume(std::move(mesh), type, false);
    v->set_transformation(Geometry::Transformation(instance_matrix(obj, inst).inverse() * world));
    v->name = name;
    int extruder_id = 0;
    if (type == ModelVolumeType::MODEL_PART && obj->config.has("extruder"))
        extruder_id = obj->config.opt_int("extruder");
    v->config.set_key_value("extruder", new ConfigOptionInt(extruder_id));
    v->source.is_from_builtin_objects = true;
    return v;
}

// Object list, plates and canvas after parts were added or changed. Returns the parts' indexes
// after Bambu Studio re-sorts them (parts first, then negative volumes, modifiers, blockers...).
std::vector<int> refresh_parts(int obj_idx, const std::vector<ModelVolume*>& added)
{
    ModelObject* obj = plater()->model().objects[obj_idx];
    obj->invalidate_bounding_box();
    ObjectList* list = wxGetApp().obj_list();
    list->reorder_volumes_and_get_selection(obj_idx);
    bool has_part = false;
    std::vector<int> idxs;
    for (ModelVolume* v : added) {
        idxs.push_back(volume_index_of(obj, v));
        has_part = has_part || v->is_model_part();
    }
    if (has_part)
        plater()->get_view3D_canvas3D()->update_instance_printable_state_for_object(size_t(obj_idx));
    for (size_t k = 0; k < obj->instances.size(); ++k)
        plates().notify_instance_update(obj_idx, int(k));
    plater()->changed_object(obj_idx);
    return idxs;
}

TriangleMesh centred_primitive(const std::string& shape, const Vec3d& size, std::string& err)
{
    indexed_triangle_set its;
    const double         fa = 2. * PI / 96.;
    if (shape == "box")
        its = its_make_cube(1., 1., 1.);
    else if (shape == "cylinder")
        its = its_make_cylinder(0.5, 1., fa);
    else if (shape == "cone")
        its = its_make_cone(0.5, 1., fa);
    else if (shape == "sphere")
        its = its_make_sphere(0.5, fa);
    else {
        err = "shape must be box, cylinder, cone or sphere.";
        return {};
    }
    TriangleMesh mesh(std::move(its));
    const BoundingBoxf3 bb = mesh.bounding_box();
    mesh.translate(-bb.center().cast<float>());
    mesh.scale(size.cast<float>());
    return mesh;
}

Transform3d pose(const Vec3d& center, const Vec3d& rotation_deg)
{
    Transform3d t = Transform3d::Identity();
    t.translate(center);
    t.rotate(Eigen::AngleAxisd(Geometry::deg2rad(rotation_deg.z()), Vec3d::UnitZ()) *
             Eigen::AngleAxisd(Geometry::deg2rad(rotation_deg.y()), Vec3d::UnitY()) *
             Eigen::AngleAxisd(Geometry::deg2rad(rotation_deg.x()), Vec3d::UnitX()));
    return t;
}

Transform3d pose_along(const Vec3d& center, const Vec3d& axis)
{
    Transform3d t = Transform3d::Identity();
    t.translate(center);
    t.rotate(Eigen::Quaterniond::FromTwoVectors(Vec3d::UnitZ(), axis));
    return t;
}

json tool_add_part(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    ModelObject* obj = plater()->model().objects[obj_idx];
    if (obj->instances.empty())
        return error("The object has no instances.");
    if (obj->is_cut())
        return error("Parts cannot be added to a cut object over MCP.");

    std::string type_s;
    ModelVolumeType type;
    if (!arg_string(args, "type", type_s) || !parse_part_type(type_s, type))
        return error("type must be modifier, support_blocker, support_enforcer, negative_volume or part.");
    std::string shape = "box";
    arg_string(args, "shape", shape);

    const BoundingBoxf3 obb = obj->instance_bounding_box(0);
    Vec3d size = Vec3d::Zero();
    if (!arg_vec3(args, "size", size)) {
        double d = 0., h = 0.;
        const bool has_d = arg_number(args, "diameter", d);
        if (has_d && arg_number(args, "height", h))
            size = Vec3d(d, d, h);
        else if (has_d && shape == "sphere")
            size = Vec3d(d, d, d);
        else
            return error("Give size [x, y, z] in mm (for a cylinder or cone: [diameter, diameter, height]), or diameter and height.");
    }
    if (size.minCoeff() <= 0. || size.maxCoeff() > 10000.)
        return error("size must be positive (mm).");
    Vec3d center = obb.center();
    arg_vec3(args, "center", center);
    const int inst = instance_at(obj, center);

    Transform3d world;
    Vec3d axis, rot = Vec3d::Zero();
    if (arg_direction(args, "axis", axis))
        world = pose_along(center, axis);
    else {
        arg_vec3(args, "rotation", rot);
        world = pose(center, rot);
    }

    TriangleMesh mesh = centred_primitive(shape, size, err);
    if (!err.empty())
        return error(err);

    std::string name;
    if (!arg_string(args, "name", name) || name.empty())
        name = type_s + "-" + shape;

    json applied = json::object(), errors = json::object();
    DynamicPrintConfig staged;
    const auto params_it = args.find("settings");
    if (params_it != args.end() && !params_it->is_null()) {
        if (type != ModelVolumeType::PARAMETER_MODIFIER && type != ModelVolumeType::MODEL_PART)
            return error("settings only apply to a modifier or a part.");
        if (!params_it->is_object())
            return error("settings must be an object of key: value.");
        stage_params(staged, *params_it, applied, errors);
        if (!errors.empty())
            return {{"error", "Some settings were rejected; nothing was added."}, {"errors", errors}};
    }

    std::vector<int> idxs;
    const auto       order_before = volume_order(obj);
    {
        Plater::TakeSnapshot snapshot(plater(), "Add " + type_s + " (MCP)");
        ModelVolume* v = add_world_volume(obj, std::move(mesh), type, world, name, inst);
        if (!staged.empty())
            v->config.assign_config(staged);
        idxs = refresh_parts(obj_idx, {v});
    }
    json res = {{"object", object_json(obj_idx)}, {"part", part_json(obj, size_t(idxs.front()), inst)}};
    if (!applied.empty())
        res["settings"] = applied;
    json notes = json::array();
    if (others_renumbered(obj, order_before))
        notes.push_back("Other parts' volume_index values changed (parts are sorted by type); call get_object_settings.");
    if (obj->instances.size() > 1)
        notes.push_back("The object has several instances; the part was placed relative to instance " + std::to_string(inst) +
                        " and appears in all of them.");
    if (!notes.empty())
        res["notes"] = notes;
    return res;
}

json tool_find_surface(const json& args)
{
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    const ModelObject* obj = plater()->model().objects[obj_idx];
    if (obj->instances.empty())
        return error("The object has no instances.");
    int inst = 0;
    const bool has_inst = arg_int(args, "instance", inst);
    if (has_inst && (inst < 0 || inst >= int(obj->instances.size())))
        return error("instance must be 0 to " + std::to_string(int(obj->instances.size()) - 1) + ".");
    Vec3d point = obj->instance_bounding_box(size_t(inst)).center(), dir = -Vec3d::UnitZ();
    const bool has_point = arg_vec3(args, "point", point);
    arg_direction(args, "direction", dir);
    if (has_point && !has_inst)
        inst = instance_at(obj, point);
    const BoundingBoxf3 bb = obj->instance_bounding_box(size_t(inst));

    const std::vector<RayHit> hits = cast_line(obj, point, dir, inst);
    json list = json::array(), solid = json::array();
    for (size_t i = 0; i < hits.size() && i < 64; ++i)
        list.push_back({{"position_mm", vec_json(hits[i].pos)}, {"normal", vec_json(hits[i].normal)},
                        {"surface", hits[i].enters ? "enters" : "exits"}});
    for (size_t i = 0; i + 1 < hits.size(); ++i)
        if (hits[i].enters && !hits[i + 1].enters)
            solid.push_back({{"from_mm", vec_json(hits[i].pos)}, {"to_mm", vec_json(hits[i + 1].pos)},
                             {"thickness_mm", round2(hits[i + 1].t - hits[i].t)}});
    json res = {{"object", object_json(obj_idx)},
                {"instance", inst},
                {"bounding_box", {{"min_mm", vec_json(bb.min)}, {"max_mm", vec_json(bb.max)}}},
                {"line", {{"point_mm", vec_json(point)}, {"direction", vec_json(dir)}}},
                {"hits", list},
                {"solid_spans", solid}};
    if (hits.empty())
        res["note"] = "The line misses the object's solid parts.";
    return res;
}

json tool_add_hole(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    ModelObject* obj = plater()->model().objects[obj_idx];
    if (obj->instances.empty())
        return error("The object has no instances.");
    if (obj->is_cut())
        return error("Holes cannot be added to a cut object over MCP.");

    Vec3d pos, dir = -Vec3d::UnitZ();
    if (!arg_vec3(args, "position", pos))
        return error("position [x, y, z] is required: the point on the surface where the hole opens (find_surface gives it).");
    arg_direction(args, "direction", dir);
    double d = 0.;
    if (!arg_number(args, "diameter", d) || d <= 0.)
        return error("diameter (mm) is required. For a hex hole it is the size across flats.");
    std::string shape = "round";
    arg_string(args, "shape", shape);
    if (shape != "round" && shape != "hex")
        return error("shape must be round or hex.");

    // Where the solid starts and ends along the hole's axis, on the instance whose surface is at pos.
    std::vector<RayHit> hits;
    double entry = std::numeric_limits<double>::quiet_NaN(), exit = entry;
    int    inst  = -1;
    for (int k = 0; k < int(obj->instances.size()) && inst < 0; ++k) {
        std::vector<RayHit> h = cast_line(obj, pos, dir, k);
        for (size_t i = 0; i < h.size(); ++i)
            if (h[i].enters && h[i].t > -1.0) {
                if (std::abs(h[i].t) <= 1.0) {
                    inst  = k;
                    entry = h[i].t;
                    for (size_t j = i + 1; j < h.size(); ++j)
                        if (!h[j].enters) { exit = h[j].t; break; }
                    hits = std::move(h);
                }
                break;
            }
    }
    if (inst < 0)
        return error("position is not on the surface of " + std::string(obj->instances.size() > 1 ? "any instance of " : "") +
                     "the object along direction (no surface within 1 mm). Use find_surface to get a surface point, and "
                     "direction pointing into the part.");

    const bool through = arg_bool(args, "through", false);
    double depth = 0.;
    if (through) {
        double last_exit = 0.;
        for (const RayHit& h : hits)
            if (!h.enters) last_exit = std::max(last_exit, h.t);
        depth = last_exit + 1.;
    } else if (!arg_number(args, "depth", depth) || depth <= 0.)
        return error("depth (mm) is required unless through is true.");

    // Counterbore and countersink are checked before anything is built.
    double cb_d = 0., cb_depth = 0., cs_d = 0., cs_depth = 0.;
    if (const auto cb = args.find("counterbore"); cb != args.end() && !cb->is_null()) {
        if (!cb->is_object() || !arg_number(*cb, "diameter", cb_d) || !arg_number(*cb, "depth", cb_depth) || cb_d <= d || cb_depth <= 0.)
            return error("counterbore must be {diameter, depth} with diameter larger than the hole.");
        const double limit = through && !std::isnan(exit) ? exit : depth;
        if (cb_depth >= limit)
            return error("The counterbore (" + mm(cb_depth) + " mm) must be shallower than the " +
                         (through ? "part here (" : "hole (") + mm(limit) + " mm), or it leaves nothing for the head to sit on.");
    }
    if (const auto cs = args.find("countersink"); cs != args.end() && !cs->is_null()) {
        if (!cs->is_object() || !arg_number(*cs, "diameter", cs_d) || cs_d <= d)
            return error("countersink must be {diameter} larger than the hole (90 degree cone).");
        cs_depth = (cs_d - d) / 2.;
        const double limit = through && !std::isnan(exit) ? exit : depth;
        if (cs_depth >= limit)
            return error("A 90 degree countersink from " + mm(cs_d) + " to " + mm(d) + " mm is " + mm(cs_depth) +
                         " mm deep, as deep as the " + (through ? "part here (" : "hole (") + mm(limit) + " mm). Make the hole deeper or the countersink smaller.");
    }

    json warnings = json::array();
    if (!through && !std::isnan(exit)) {
        const double left = exit - depth;
        if (left < 0.)
            warnings.push_back("The hole is deeper than the part here (" + mm(exit) + " mm) and breaks through.");
        else if (left < 0.8)
            warnings.push_back("Only " + mm(left) + " mm of material is left under the hole.");
    }
    // Side walls: sample lines parallel to the axis around each feature's rim.
    {
        const Vec3d u = dir.unitOrthogonal(), v = dir.cross(u);
        struct Feature { const char* what; double r, depth; };
        std::vector<Feature> features = {{"hole", (shape == "hex" ? d / std::sqrt(3.) : d / 2.), depth}};
        if (cb_d > 0.) features.push_back({"counterbore", cb_d / 2., cb_depth});
        if (cs_d > 0.) features.push_back({"countersink", cs_d / 2., std::min(0.5, cs_depth)});
        const double check_depth_cap = through ? std::max(0., (std::isnan(exit) ? depth : exit) - 0.2) : 1e9;
        std::string breaks, thin;
        for (const Feature& f : features) {
            const double fd = std::min(f.depth, check_depth_cap);
            if (fd <= 0.) continue;
            for (int k = 0; k < 8; ++k) {
                const double a   = k * PI / 4.;
                const Vec3d  off = u * std::cos(a) + v * std::sin(a);
                if (breaks.empty() && !solid_along(obj, pos + off * f.r, dir, fd, inst))
                    breaks = f.what;
                else if (thin.empty() && !solid_along(obj, pos + off * (f.r + 0.8), dir, fd, inst))
                    thin = f.what;
            }
        }
        if (!breaks.empty())
            warnings.push_back(std::string("The ") + breaks + " breaks out of the side of the part. Move it away from the edge or make it smaller.");
        else if (!thin.empty())
            warnings.push_back(std::string("Less than 0.8 mm of wall is left beside the ") + thin + ".");
    }

    const double lead = 0.5; // start above the surface so the opening is clean
    std::vector<std::pair<TriangleMesh, Transform3d>> pieces;
    std::vector<std::string>                          names;
    {
        const double h = depth + lead;
        indexed_triangle_set its = shape == "hex" ? its_make_cylinder(d / std::sqrt(3.), h, 2. * PI / 6. * 1.0001)
                                                  : its_make_cylinder(d / 2., h, 2. * PI / 96.);
        TriangleMesh m(std::move(its));
        m.translate(0.f, 0.f, float(-h / 2.));
        pieces.emplace_back(std::move(m), pose_along(pos + dir * ((depth - lead) / 2.), dir));
        names.push_back(std::string(shape == "hex" ? "Hex hole " : "Hole ") + mm(d) + " mm");
    }
    if (cb_d > 0.) {
        const double h = cb_depth + lead;
        TriangleMesh m(its_make_cylinder(cb_d / 2., h, 2. * PI / 96.));
        m.translate(0.f, 0.f, float(-h / 2.));
        pieces.emplace_back(std::move(m), pose_along(pos + dir * ((cb_depth - lead) / 2.), dir));
        names.push_back("Counterbore " + mm(cb_d) + " mm");
    }
    if (cs_d > 0.) {
        // 90 degree countersink, cut off where it reaches the hole: radius cs_d/2 at the surface
        // (cs_d/2 + lead at `lead` above it) down to d/2 at cs_depth.
        TriangleMesh m = frustum(cs_d / 2. + lead, d / 2., cs_depth + lead);
        pieces.emplace_back(std::move(m), pose_along(pos - dir * lead, dir));
        names.push_back("Countersink " + mm(cs_d) + " mm");
    }

    std::vector<int> idxs;
    const auto       order_before = volume_order(obj);
    {
        Plater::TakeSnapshot snapshot(plater(), "Add hole (MCP)");
        std::vector<ModelVolume*> added;
        for (size_t i = 0; i < pieces.size(); ++i)
            added.push_back(add_world_volume(obj, std::move(pieces[i].first), ModelVolumeType::NEGATIVE_VOLUME, pieces[i].second, names[i], inst));
        idxs = refresh_parts(obj_idx, added);
    }
    json parts = json::array();
    for (int i : idxs)
        parts.push_back(part_json(obj, size_t(i), inst));
    json res = {{"object", object_json(obj_idx)}, {"parts", parts}, {"depth_mm", round2(depth)}};
    if (others_renumbered(obj, order_before))
        res["notes"] = json::array({"Other parts' volume_index values changed (parts are sorted by type); call get_object_settings."});
    if (obj->instances.size() > 1)
        res["instance"] = inst;
    if (!warnings.empty())
        res["warnings"] = warnings;
    if (!res.contains("notes"))
        res["notes"] = json::array();
    res["notes"].push_back("Holes are negative parts, cut out when slicing. render_plate shows only solid parts, so check holes in "
                           "a slice (get_slice_result, or the preview); undo removes them.");
    return res;
}

json tool_edit_part(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    ModelObject* obj = plater()->model().objects[obj_idx];
    int vi = -1;
    if (!arg_int(args, "volume_index", vi))
        return error("volume_index is required (see get_object_settings).");
    if (vi < 0 || vi >= int(obj->volumes.size()))
        return error("volume_index " + std::to_string(vi) + " does not exist; this object's parts are 0 to " +
                     std::to_string(int(obj->volumes.size()) - 1) + ".");
    ModelVolume* v = obj->volumes[vi];
    if (obj->is_cut() && (v->is_model_part() || v->is_negative_volume()))
        return error("Parts of a cut object cannot be edited over MCP.");

    const Transform3d inst  = instance_matrix(obj);
    Transform3d       world = inst * v->get_matrix();
    const BoundingBoxf3 bb  = v->mesh().transformed_bounding_box(world);
    bool changed = false;

    Vec3d size;
    if (arg_vec3(args, "size", size)) {
        if (size.minCoeff() <= 0.)
            return error("size must be positive (mm).");
        // Scale along the part's own axes so its world bounding box gets this size (exact for unrotated parts).
        Vec3d f;
        for (int i = 0; i < 3; ++i)
            f[i] = size[i] / std::max(1e-6, bb.size()[i]);
        Transform3d s = Transform3d::Identity();
        s.translate(bb.center());
        s.scale(f);
        s.translate(-bb.center());
        world   = s * world;
        changed = true;
    }
    Vec3d rot;
    if (arg_vec3(args, "rotate", rot)) {
        const Vec3d c = v->mesh().transformed_bounding_box(world).center();
        Transform3d r = pose(c, rot);
        r.translate(-c);
        world   = r * world;
        changed = true;
    }
    Vec3d move;
    if (arg_vec3(args, "move", move)) {
        world.pretranslate(move);
        changed = true;
    }
    Vec3d center;
    if (arg_vec3(args, "center", center)) {
        world.pretranslate(center - v->mesh().transformed_bounding_box(world).center());
        changed = true;
    }
    std::string name, type_s;
    const bool  rename = arg_string(args, "name", name) && !name.empty();
    ModelVolumeType new_type = v->type();
    if (arg_string(args, "type", type_s)) {
        if (!parse_part_type(type_s, new_type))
            return error("type must be modifier, support_blocker, support_enforcer, negative_volume or part.");
        if ((v->is_model_part() || new_type == ModelVolumeType::MODEL_PART) && new_type != v->type()) {
            int solid = 0;
            for (const ModelVolume* o : obj->volumes)
                solid += o->is_model_part();
            if (v->is_model_part() && solid <= 1)
                return error("This is the object's last solid part; it cannot become a modifier or negative part.");
        }
    }
    int filament = -1;
    if (args.contains("filament")) {
        if (!args["filament"].is_number_integer())
            return error("filament must be a whole number: 1 for the first filament, 0 for the object's own.");
        filament = args["filament"].get<int>();
        const int count = int(wxGetApp().plater()->get_extruder_colors_from_plater_config().size());
        if (filament < 0 || filament > count)
            return error("filament must be 0 (the object's own) to " + std::to_string(count) + ".");
        if (new_type != ModelVolumeType::MODEL_PART && new_type != ModelVolumeType::PARAMETER_MODIFIER)
            return error("Only solid parts and modifiers print with a filament; this part is a " + volume_type(new_type) + ".");
    }
    if (!changed && !rename && new_type == v->type() && filament < 0)
        return error("Nothing to change. Give center, move, rotate, size, name, type or filament.");

    std::vector<int> idxs;
    const auto       order_before = volume_order(obj);
    {
        Plater::TakeSnapshot snapshot(plater(), "Edit part (MCP)");
        if (changed)
            v->set_transformation(Geometry::Transformation(inst.inverse() * world));
        if (rename)
            v->name = name;
        if (new_type != v->type())
            v->set_type(new_type);
        if (filament == 0)
            v->config.erase("extruder");
        else if (filament > 0)
            v->config.set_key_value("extruder", new ConfigOptionInt(filament));
        idxs = refresh_parts(obj_idx, {v});
    }
    json res = {{"object", object_json(obj_idx)}, {"part", part_json(obj, size_t(idxs.front()))}};
    if (others_renumbered(obj, order_before))
        res["note"] = "Parts were re-sorted by type: this part is now volume_index " + std::to_string(idxs.front()) +
                      " and other parts' indexes may have changed; call get_object_settings.";
    return res;
}

json tool_delete_part(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    ModelObject* obj = plater()->model().objects[obj_idx];
    int vi = -1;
    if (!arg_int(args, "volume_index", vi))
        return error("volume_index is required (see get_object_settings).");
    if (vi < 0 || vi >= int(obj->volumes.size()))
        return error("volume_index " + std::to_string(vi) + " does not exist; this object's parts are 0 to " +
                     std::to_string(int(obj->volumes.size()) - 1) + ".");
    const ModelVolume* v = obj->volumes[vi];
    if (obj->is_cut())
        return error("Parts of a cut object cannot be deleted over MCP.");
    if (v->is_model_part()) {
        int solid = 0;
        for (const ModelVolume* o : obj->volumes)
            solid += o->is_model_part();
        if (solid <= 1)
            return error("This is the object's last solid part. Use delete_object to delete the object.");
    }
    const std::string name = v->name, type = volume_type(v->type());
    {
        Plater::TakeSnapshot snapshot(plater(), "Delete part (MCP)");
        ObjectList* list = wxGetApp().obj_list();
        if (!list->del_subobject_from_object(obj_idx, vi, itVolume))
            return error("Bambu Studio did not delete the part.");
        list->delete_volume_from_list(size_t(obj_idx), size_t(vi));
        list->update_info_items(size_t(obj_idx));
        refresh_parts(obj_idx, {});
    }
    return {{"deleted", {{"index", vi}, {"name", name}, {"type", type}}}, {"object", object_json(obj_idx)},
            {"note", "Indexes of later parts shifted down by one."}};
}

json tool_undo(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    bool redo = false;
    std::string action = "undo";
    arg_string(args, "action", action);
    if (action == "redo")
        redo = true;
    else if (action != "undo")
        return error("action must be undo or redo.");
    int steps = 1;
    arg_int(args, "steps", steps);
    if (steps < 1 || steps > 20)
        return error("steps must be 1 to 20.");
    if (plater()->is_assemble_undo_stack_active())
        return error("The assembly view is open; undo there is not supported over MCP.");
    json done = json::array();
    for (int i = 0; i < steps; ++i) {
        std::string name;
        plater()->undo_redo_topmost_string_getter(!redo, name);
        const size_t before = plater()->get_active_snapshot_time();
        if (redo) plater()->redo(); else plater()->undo();
        if (plater()->get_active_snapshot_time() == before)
            break;
        done.push_back(name.empty() ? "(unnamed step)" : name);
    }
    if (done.empty())
        return error(std::string("There is nothing to ") + action + ".");
    return {{redo ? "redone" : "undone", done}, {"objects", plater()->model().objects.size()},
            {"note", "Object indexes may have changed; call list_objects."}};
}

// ---------------------------------------------------------------------------------------------
// Tools: rotate, lay flat, auto orient, scale, fit
// ---------------------------------------------------------------------------------------------

constexpr double DEG = M_PI / 180.;

bool has_object_arg(const json& args)
{
    return args.contains("object_id") || args.contains("object_index") || args.contains("object_name");
}

// The instance given by "instance", or all of them.
bool target_instances(const ModelObject* obj, const json& args, std::vector<size_t>& out, std::string& err)
{
    if (obj->instances.empty()) {
        err = "The object has no instances.";
        return false;
    }
    int k = -1;
    if (arg_int(args, "instance", k)) {
        if (k < 0 || k >= int(obj->instances.size())) {
            err = "instance must be 0 to " + std::to_string(obj->instances.size() - 1) + ".";
            return false;
        }
        out = {size_t(k)};
    } else
        for (size_t i = 0; i < obj->instances.size(); ++i)
            out.push_back(i);
    return true;
}

std::vector<Vec3d> footprint_centers(const ModelObject* obj, const std::vector<size_t>& insts)
{
    std::vector<Vec3d> c;
    for (size_t k : insts)
        c.push_back(obj->instance_bounding_box(k).center());
    return c;
}

// Changes an instance's matrix directly. Bambu Studio's set_scaling_factor/set_rotation rebuild the matrix from a
// decomposition that is wrong for mirrored and rotated instances (it drops the rotation and the mirror).
void set_instance_linear(ModelInstance* mi, const Matrix3d& linear)
{
    Transform3d m  = mi->get_matrix();
    m.linear()     = linear;
    mi->set_transformation(Geometry::Transformation(m));
}

// Rotation (degrees), scale along the object's own axes and mirror, read from the matrix itself.
void decompose(const ModelInstance* mi, Vec3d& rotation_deg, Vec3d& scale, bool& mirrored)
{
    Matrix3d L = mi->get_matrix(true).linear();
    mirrored   = L.determinant() < 0.;
    if (mirrored)
        L.col(0) = -L.col(0);
    for (int i = 0; i < 3; ++i) {
        scale[i] = L.col(i).norm();
        if (scale[i] > 1e-12)
            L.col(i) /= scale[i];
    }
    rotation_deg = Geometry::extract_euler_angles(L) / DEG;
}

// After a rotation or scale: centre each instance's footprint on its target, put it on the bed, refresh the plates.
void settle_instances(int obj_idx, const std::vector<size_t>& insts, const std::vector<Vec3d>& centers)
{
    ModelObject* obj = plater()->model().objects[obj_idx];
    obj->invalidate_bounding_box();
    for (size_t j = 0; j < insts.size(); ++j) {
        ModelInstance*      mi = obj->instances[insts[j]];
        const BoundingBoxf3 bb = obj->instance_bounding_box(insts[j]);
        Vec3d               shift(centers[j].x() - bb.center().x(), centers[j].y() - bb.center().y(), -bb.min.z());
        mi->set_offset(mi->get_offset() + shift);
    }
    obj->invalidate_bounding_box();
    for (size_t k = 0; k < obj->instances.size(); ++k)
        plates().notify_instance_update(obj_idx, int(k));
    plater()->update();
}

json placed_json(int obj_idx, const std::vector<size_t>& insts)
{
    const ModelObject* obj  = plater()->model().objects[obj_idx];
    json               list = json::array();
    for (size_t k : insts) {
        const BoundingBoxf3 bb = obj->instance_bounding_box(k);
        Vec3d               rot, scale;
        bool                mirrored = false;
        decompose(obj->instances[k], rot, scale, mirrored);
        json j = {{"instance", int(k)},
                  {"rotation_deg", vec_json(rot)},
                  {"scale", vec_json(scale)},
                  {"size_mm", vec_json(bb.size())},
                  {"center_mm", vec_json(bb.center())}};
        if (mirrored)
            j["mirrored"] = true;
        list.push_back(j);
    }
    json res   = {{"object", object_json(obj_idx)}, {"instances", list}};
    const int plate = plates().find_instance(obj_idx, int(insts.front()));
    if (plate >= 0) {
        json p = problems_for_plate(plate);
        if (!p.empty())
            res["plate_problems"] = p;
    }
    return res;
}

void rotate_instances(int obj_idx, const std::vector<size_t>& insts, const std::vector<Matrix3d>& rots, const std::string& step,
                      const std::vector<Vec3d>* centers = nullptr)
{
    ModelObject*             obj = plater()->model().objects[obj_idx];
    const std::vector<Vec3d> old = centers ? *centers : footprint_centers(obj, insts);
    plater()->take_snapshot(step);
    for (size_t j = 0; j < insts.size(); ++j)
        set_instance_linear(obj->instances[insts[j]], rots[j] * obj->instances[insts[j]]->get_matrix(true).linear());
    settle_instances(obj_idx, insts, old);
}

// Rotation [x, y, z] degrees about the plate axes, applied x, then y, then z.
Matrix3d xyz_rotation(const Vec3d& deg)
{
    return (Eigen::AngleAxisd(deg.z() * DEG, Vec3d::UnitZ()) * Eigen::AngleAxisd(deg.y() * DEG, Vec3d::UnitY()) *
            Eigen::AngleAxisd(deg.x() * DEG, Vec3d::UnitX()))
        .toRotationMatrix();
}

bool is_quarter_turn(double deg) { return std::abs(std::remainder(deg, 90.)) < 1e-6; }

const char* const TILT_NOTE = "The part is now tilted: it usually needs supports (set_object_settings {\"enable_support\": true}). "
                              "Check the slice with get_slice_result.";

json tool_rotate_object(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    Vec3d deg = Vec3d::Zero();
    if (!arg_vec3(args, "rotation", deg))
        return error("rotation [x, y, z] in degrees is required.");
    if (deg.cwiseAbs().maxCoeff() < 1e-9)
        return error("rotation is all zero; nothing to do.");
    ModelObject*        obj = plater()->model().objects[obj_idx];
    std::vector<size_t> insts;
    if (!target_instances(obj, args, insts, err))
        return error(err);
    rotate_instances(obj_idx, insts, std::vector<Matrix3d>(insts.size(), xyz_rotation(deg)), "Rotate object (MCP)");
    json res = placed_json(obj_idx, insts);
    if (!is_quarter_turn(deg.x()) || !is_quarter_turn(deg.y()))
        res["notes"] = json::array({TILT_NOTE});
    return res;
}

struct FlatFace
{
    Vec3d  normal;
    double area;
};

// Flat faces of the object's convex hull, i.e. what it can rest on, in plate directions (no translation), largest first.
std::vector<FlatFace> hull_faces(const ModelObject* obj, size_t inst)
{
    TriangleMesh hull = obj->raw_mesh().convex_hull_3d();
    hull.transform(obj->instances[inst]->get_matrix(true), true);
    std::vector<FlatFace> faces;
    const double          tol = std::cos(1. * DEG);
    for (const Vec3i32& f : hull.its.indices) {
        const Vec3d a = hull.its.vertices[f[0]].cast<double>(), b = hull.its.vertices[f[1]].cast<double>(),
                    c = hull.its.vertices[f[2]].cast<double>();
        Vec3d        n  = (b - a).cross(c - a);
        const double n2 = n.norm();
        if (n2 < 1e-9)
            continue;
        n /= n2;
        auto it = std::find_if(faces.begin(), faces.end(), [&](const FlatFace& g) { return g.normal.dot(n) > tol; });
        if (it == faces.end())
            faces.push_back({n, n2 / 2.});
        else
            it->area += n2 / 2.;
    }
    std::sort(faces.begin(), faces.end(), [](const FlatFace& l, const FlatFace& r) { return l.area > r.area; });
    return faces;
}

json tool_lay_flat(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    ModelObject*        obj = plater()->model().objects[obj_idx];
    std::vector<size_t> insts;
    if (!target_instances(obj, args, insts, err))
        return error(err);

    const size_t          first = insts.front();
    std::vector<FlatFace> faces = hull_faces(obj, first);
    if (faces.empty())
        return error("The object has no faces to lay on.");
    json candidates = json::array();
    for (size_t i = 0; i < faces.size() && i < 6; ++i)
        candidates.push_back({{"face_direction", vec_json(faces[i].normal)}, {"area_mm2", std::lround(faces[i].area)}});

    Vec3d dir;
    if (!arg_direction(args, "face_direction", dir)) {
        int pick = 0;
        if (arg_int(args, "candidate", pick) && (pick < 0 || pick >= int(candidates.size())))
            return error("candidate must be 0 to " + std::to_string(candidates.size() - 1) + ".");
        dir = faces[size_t(pick)].normal;
    }
    // The direction is given for the first instance; carry it to the others through the object's own frame.
    const Matrix3d L0    = obj->instances[first]->get_matrix(true).linear();
    const Vec3d    local = (L0.transpose() * dir).normalized();
    std::vector<Matrix3d> rots;
    bool                  any = false;
    for (size_t k : insts) {
        const Matrix3d L = obj->instances[k]->get_matrix(true).linear();
        const Vec3d    n = (L.inverse().transpose() * local).normalized();
        rots.push_back(Eigen::Quaterniond::FromTwoVectors(n, -Vec3d::UnitZ()).toRotationMatrix());
        any |= n.dot(-Vec3d::UnitZ()) < std::cos(0.05 * DEG);
    }
    if (!any)
        return {{"status", "already flat"}, {"faces", candidates}};
    rotate_instances(obj_idx, insts, rots, "Lay on face (MCP)");
    json res     = placed_json(obj_idx, insts);
    res["faces"] = candidates;
    res["notes"] = json::array({"faces lists the flat faces of the part's convex hull (what it can rest on), largest first, as they "
                                "were before this change. Use candidate or face_direction to pick another; undo reverts."});
    return res;
}

json tool_auto_orient(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    if (has_object_arg(args)) {
        const int obj_idx = resolve_object(args, err);
        if (obj_idx < 0)
            return error(err);
        GLCanvas3D* canvas = plater()->get_view3D_canvas3D();
        if (!canvas)
            return error("The 3D view is not available.");
        canvas->get_selection().add_object(unsigned(obj_idx), true);
        plater()->set_prepare_state(Job::PREPARE_STATE_DEFAULT);
        plater()->orient();
        return {{"status", "orienting"}, {"object", object_json(obj_idx)},
                {"note", "Bambu Studio's auto-orient runs in the background (list_plates shows 'busy'). It picks the orientation with "
                         "the least overhang; check the result with list_objects or render_plate. undo reverts."}};
    }
    const int plate = resolve_plate(args, "plate_index", err);
    if (plate < 0)
        return error(err);
    plater()->select_plate(plate, false);
    plater()->set_prepare_state(Job::PREPARE_STATE_MENU);
    plater()->orient();
    return {{"status", "orienting"}, {"plate", plate},
            {"note", "Auto-orients every object on the plate in the background (list_plates shows 'busy'); locked plates are skipped. "
                     "Objects can then overlap: arrange the plate afterwards."}};
}

json tool_scale_object(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    double u = 0.;
    Vec3d  f = Vec3d::Ones();
    const bool has_u = arg_number(args, "factor", u), has_f = arg_vec3(args, "factors", f);
    if (has_u == has_f)
        return error("Give factor (uniform, e.g. 1.5 = 150%) or factors [x, y, z], not both.");
    if (has_u)
        f = Vec3d(u, u, u);
    if (f.minCoeff() < 0.01 || f.maxCoeff() > 100.)
        return error("Scale factors must be between 0.01 and 100 (1 = unchanged).");
    ModelObject*        obj = plater()->model().objects[obj_idx];
    std::vector<size_t> insts;
    if (!target_instances(obj, args, insts, err))
        return error(err);
    const std::vector<Vec3d> old = footprint_centers(obj, insts);
    plater()->take_snapshot("Scale object (MCP)");
    for (size_t k : insts)
        set_instance_linear(obj->instances[k], obj->instances[k]->get_matrix(true).linear() * f.asDiagonal());
    settle_instances(obj_idx, insts, old);
    json res = placed_json(obj_idx, insts);
    if (has_f)
        res["notes"] = json::array({"factors scale along the object's own axes, like the Scale fields in Bambu Studio; for a rotated "
                                    "object they are not the plate's x, y and z."});
    return res;
}

struct FitOption
{
    Vec3d    base_deg;
    double   z_deg;
    Vec3d    size;
    double   score; // largest of footprint/bed and height/printable height; <= 1 fits
};

json tool_find_fit(const json& args)
{
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    ModelObject* obj  = plater()->model().objects[obj_idx];
    int          inst = 0;
    if (obj->instances.empty())
        return error("The object has no instances.");
    if (arg_int(args, "instance", inst) && (inst < 0 || inst >= int(obj->instances.size())))
        return error("instance must be 0 to " + std::to_string(obj->instances.size() - 1) + ".");
    int plate_idx = plates().find_instance(obj_idx, inst);
    if (args.contains("plate_index") || plate_idx < 0)
        if ((plate_idx = resolve_plate(args, "plate_index", err)) < 0)
            return error(err);
    double margin = 3.;
    arg_number(args, "margin_mm", margin);
    if (margin < 0. || margin > 50.)
        return error("margin_mm must be 0 to 50.");
    const bool apply = arg_bool(args, "apply", false);
    if (apply && jobs_busy())
        return error(BUSY_MSG);

    PartPlate*          plate  = plates().get_plate(plate_idx);
    const BoundingBoxf3 pb     = plate->get_bounding_box();
    const double        bw     = pb.size().x() - 2. * margin, bh = pb.size().y() - 2. * margin;
    const DynamicPrintConfig& printer = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    const double        height = printer.has("printable_height") ? printer.opt_float("printable_height") : 1e9;
    if (bw <= 0. || bh <= 0.)
        return error("margin_mm leaves no room on the plate.");

    TriangleMesh hull = obj->raw_mesh().convex_hull_3d();
    const Matrix3d L  = obj->instances[inst]->get_matrix(true).linear();
    std::vector<Vec3d> pts;
    for (const Vec3f& v : hull.its.vertices)
        pts.push_back(L * v.cast<double>());

    const std::vector<std::pair<Vec3d, const char*>> bases = {
        {{0, 0, 0}, "as placed"},          {{90, 0, 0}, "tipped 90 about x"}, {{-90, 0, 0}, "tipped -90 about x"},
        {{0, 90, 0}, "tipped 90 about y"}, {{0, -90, 0}, "tipped -90 about y"}, {{180, 0, 0}, "upside down"}};
    std::vector<FitOption> best;
    for (const auto& b : bases) {
        const Matrix3d B = xyz_rotation(b.first);
        std::vector<Vec3d> q;
        double zmin = 1e18, zmax = -1e18;
        for (const Vec3d& p : pts) {
            q.push_back(B * p);
            zmin = std::min(zmin, q.back().z());
            zmax = std::max(zmax, q.back().z());
        }
        FitOption o{b.first, 0., Vec3d::Zero(), 1e18};
        // Smallest turn first, so an orientation that already fits stays put.
        for (int step = 0; step <= 180; ++step) {
            const double a = (step % 2 ? 1 : -1) * double((step + 1) / 2) * 0.5;
            if (a < -90. || a >= 90.)
                continue;
            const double c = std::cos(a * DEG), s = std::sin(a * DEG);
            double xmin = 1e18, xmax = -1e18, ymin = 1e18, ymax = -1e18;
            for (const Vec3d& p : q) {
                const double x = c * p.x() - s * p.y(), y = s * p.x() + c * p.y();
                xmin = std::min(xmin, x), xmax = std::max(xmax, x), ymin = std::min(ymin, y), ymax = std::max(ymax, y);
            }
            const double score = std::max({(xmax - xmin) / bw, (ymax - ymin) / bh, (zmax - zmin) / height});
            if (score < o.score - 1e-9 && !(o.score <= 1. && score <= 1.)) {
                o.z_deg = a;
                o.size  = Vec3d(xmax - xmin, ymax - ymin, zmax - zmin);
                o.score = score;
            }
        }
        best.push_back(o);
    }

    // Prefer: fits as placed; else the fitting option with the lowest height (steadier, quicker); else the closest.
    int pick = -1;
    for (size_t i = 0; i < best.size(); ++i)
        if (best[i].score <= 1. && (pick < 0 || (pick != 0 && best[i].size.z() < best[size_t(pick)].size.z() - 0.01)))
            pick = int(i);
    const bool fits = pick >= 0;
    if (!fits)
        pick = int(std::min_element(best.begin(), best.end(), [](const FitOption& l, const FitOption& r) { return l.score < r.score; }) -
                   best.begin());

    json options = json::array();
    for (size_t i = 0; i < best.size(); ++i)
        options.push_back({{"orientation", bases[i].second}, {"rotation", vec_json(best[i].base_deg)}, {"then_turn_z_deg", best[i].z_deg},
                           {"size_mm", vec_json(best[i].size)}, {"fits", best[i].score <= 1.}});
    const FitOption& o   = best[size_t(pick)];
    const BoundingBoxf3 now = obj->instance_bounding_box(size_t(inst));
    json res = {{"plate", plate_idx},
                {"usable_area_mm", json::array({round2(bw), round2(bh)})},
                {"printable_height_mm", height < 1e8 ? json(round2(height)) : json(nullptr)},
                {"margin_mm", margin},
                {"current_size_mm", vec_json(now.size())},
                {"fits", fits},
                {"best", options[size_t(pick)]},
                {"options", options}};
    json notes = json::array();
    if (!fits)
        notes.push_back("It does not fit in any of these orientations. Scaling it by " + mm(std::floor(100. / o.score) / 100.) +
                        " (scale_object) would make the closest one fit; otherwise cut it into pieces.");
    if (!plate->get_exclude_areas().empty())
        notes.push_back("This printer has excluded areas on the plate; they are not counted here. Arrange avoids them.");
    if (apply && fits) {
        if (o.score <= 1. && pick == 0 && std::abs(o.z_deg) < 1e-9)
            notes.push_back("It already fits as placed; nothing was changed.");
        else {
            const Matrix3d R = Eigen::AngleAxisd(o.z_deg * DEG, Vec3d::UnitZ()).toRotationMatrix() * xyz_rotation(o.base_deg);
            const std::vector<Vec3d> center = {pb.center()};
            rotate_instances(obj_idx, {size_t(inst)}, {R}, "Rotate to fit (MCP)", &center);
            res["applied"] = placed_json(obj_idx, {size_t(inst)});
            notes.push_back("Rotated and moved to the plate's centre. Other objects may now overlap it: arrange the plate.");
        }
    } else if (apply)
        notes.push_back("Nothing was changed because it does not fit.");
    if (!notes.empty())
        res["notes"] = notes;
    return res;
}

// ---------------------------------------------------------------------------------------------
// Tools: cut and split
// ---------------------------------------------------------------------------------------------

// How far solid extends from p along +dir (up) and -dir (down); false when p is not inside solid.
bool solid_span_at(const ModelObject* obj, const Vec3d& p, const Vec3d& dir, int inst, double& up, double& down)
{
    const std::vector<RayHit> hits = cast_line(obj, p, dir, inst);
    for (size_t i = 0; i < hits.size(); ++i) {
        if (!hits[i].enters)
            continue;
        size_t j = i + 1;
        while (j < hits.size() && hits[j].enters) ++j;
        if (j == hits.size())
            return false;
        if (hits[i].t <= 0. && hits[j].t >= 0.) {
            up   = hits[j].t;
            down = -hits[i].t;
            return true;
        }
        i = j;
    }
    return false;
}

json new_objects_json(const std::set<long long>& before)
{
    json out = json::array();
    const Model& model = plater()->model();
    for (size_t i = 0; i < model.objects.size(); ++i)
        if (!before.count((long long) model.objects[i]->id().id)) {
            json j = object_json(int(i));
            size_t open = 0;
            for (const ModelVolume* v : model.objects[i]->volumes)
                if (v->is_model_part())
                    open += its_num_open_edges(v->mesh().its);
            if (open > 0)
                j["open_edges"] = open;
            out.push_back(j);
        }
    return out;
}

std::set<long long> object_ids()
{
    std::set<long long> ids;
    for (const ModelObject* o : plater()->model().objects)
        ids.insert((long long) o->id().id);
    return ids;
}

bool parse_connector(const json& c, CutConnectorAttributes& a, double& diameter, double& depth, double& clearance,
                     double& depth_clearance, Vec3d& pos, bool& has_pos, std::string& err)
{
    static const std::map<std::string, CutConnectorType>  types  = {{"plug", CutConnectorType::Plug}, {"dowel", CutConnectorType::Dowel},
                                                                    {"snap", CutConnectorType::Snap}};
    static const std::map<std::string, CutConnectorShape> shapes = {{"circle", CutConnectorShape::Circle}, {"square", CutConnectorShape::Square},
                                                                    {"hexagon", CutConnectorShape::Hexagon}, {"triangle", CutConnectorShape::Triangle}};
    static const std::map<std::string, CutConnectorStyle> styles = {{"prism", CutConnectorStyle::Prizm}, {"frustum", CutConnectorStyle::Frustum}};
    if (!c.is_object()) {
        err = "Each connector must be an object, e.g. {\"type\": \"plug\", \"position\": [x, y, z]}.";
        return false;
    }
    auto pick = [&](const char* key, auto& map, auto& out) {
        if (const auto it = c.find(key); it != c.end()) {
            const auto m = it->is_string() ? map.find(it->template get<std::string>()) : map.end();
            if (m == map.end()) {
                err = std::string("Unknown connector ") + key + ".";
                return false;
            }
            out = m->second;
        }
        return true;
    };
    a = CutConnectorAttributes(CutConnectorType::Plug, CutConnectorStyle::Prizm, CutConnectorShape::Circle);
    if (!pick("type", types, a.type) || !pick("shape", shapes, a.shape) || !pick("style", styles, a.style))
        return false;
    diameter = 5.;
    depth    = a.type == CutConnectorType::Dowel ? 10. : 5.;
    clearance = 0.1, depth_clearance = 0.2;
    arg_number(c, "diameter", diameter);
    arg_number(c, "depth", depth);
    arg_number(c, "clearance", clearance);
    arg_number(c, "depth_clearance", depth_clearance);
    if (diameter < 1. || diameter > 100. || depth < 1. || depth > 100.) {
        err = "Connector diameter and depth must be 1 to 100 mm.";
        return false;
    }
    if (clearance < 0. || clearance > 2. || depth_clearance < 0. || depth_clearance > 5.) {
        err = "Connector clearance must be 0 to 2 mm and depth_clearance 0 to 5 mm.";
        return false;
    }
    has_pos = arg_vec3(c, "position", pos);
    return true;
}

json tool_cut_object(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    ModelObject* obj  = plater()->model().objects[obj_idx];
    int          inst = 0;
    if (obj->instances.empty())
        return error("The object has no instances.");
    if (arg_int(args, "instance", inst) && (inst < 0 || inst >= int(obj->instances.size())))
        return error("instance must be 0 to " + std::to_string(obj->instances.size() - 1) + ".");
    const BoundingBoxf3 bb = obj->instance_bounding_box(size_t(inst));

    // The plane: a height, or a point and a normal (the normal points to the "upper" side).
    Vec3d  point = bb.center(), normal = Vec3d::UnitZ();
    double height = 0.;
    const bool has_height = arg_number(args, "height", height);
    const bool has_point  = arg_vec3(args, "point", point);
    if (has_height == has_point)
        return error("Give height (a horizontal cut, mm above the bed) or point [x, y, z] with an optional normal, not both.");
    if (has_height)
        point.z() = height;
    else
        arg_direction(args, "normal", normal);

    std::string keep = "both";
    arg_string(args, "keep", keep);
    if (keep != "both" && keep != "upper" && keep != "lower")
        return error("keep must be both, upper or lower.");
    const bool keep_upper = keep != "lower", keep_lower = keep != "upper";
    const bool flip_upper = arg_bool(args, "flip_upper", true);
    const bool place_lower = arg_bool(args, "place_lower_on_cut", false);
    const bool as_parts   = arg_bool(args, "as_parts", false);
    if (as_parts && keep != "both")
        return error("as_parts needs keep both.");

    // The plane has to go through the part.
    {
        double lo = 1e18, hi = -1e18;
        TriangleMesh hull = obj->raw_mesh().convex_hull_3d();
        hull.transform(instance_matrix(obj, inst));
        for (const Vec3f& v : hull.its.vertices) {
            const double d = (v.cast<double>() - point).dot(normal);
            lo = std::min(lo, d), hi = std::max(hi, d);
        }
        if (lo > -0.05 || hi < 0.05)
            return error("The plane does not go through the object (it spans " + mm(lo) + " to " + mm(hi) + " mm from the plane).");
    }
    if ((obj->is_mm_painted() || obj->is_fuzzy_skin_painted() || obj->is_fdm_support_painted() || obj->is_seam_painted()) &&
        !arg_bool(args, "allow_paint_loss", false))
        return error("The object has painted colour, supports, seam or fuzzy skin, which may not survive the cut. Pass allow_paint_loss: true "
                     "after the user agrees.");

    // Connectors, on the cut plane.
    struct Conn { CutConnectorAttributes a; double d, h, c, hc; Vec3d p; };
    std::vector<Conn> conns;
    json warnings = json::array();
    if (const auto it = args.find("connectors"); it != args.end() && !it->is_null()) {
        if (!it->is_array() || it->size() > 20)
            return error("connectors must be a list of up to 20 connectors.");
        if (keep != "both" || as_parts)
            return error("Connectors need keep both and separate objects (as_parts false).");
        const Vec3d u = normal.unitOrthogonal(), v = normal.cross(u);
        for (size_t i = 0; i < it->size(); ++i) {
            Conn c;
            bool has_pos = false;
            if (!parse_connector((*it)[i], c.a, c.d, c.h, c.c, c.hc, c.p, has_pos, err))
                return error("Connector " + std::to_string(i) + ": " + err);
            if (!has_pos)
                c.p = point;
            c.p -= (c.p - point).dot(normal) * normal; // onto the plane
            const std::string who = "Connector " + std::to_string(i) + " at " + vec_json(c.p).dump();
            double up = 0., down = 0.;
            if (!solid_span_at(obj, c.p, normal, inst, up, down))
                return error(who + " is not inside the cut face. Use find_surface to find solid, or leave position out for the plane's point.");
            const double r = c.d / 2. + c.c;
            for (int k = 0; k < 8; ++k) {
                const Vec3d q = c.p + r * (std::cos(k * M_PI / 4.) * u + std::sin(k * M_PI / 4.) * v);
                double qu = 0., qd = 0.;
                if (!solid_span_at(obj, q, normal, inst, qu, qd)) {
                    warnings.push_back(who + ": its edge (" + mm(c.d) + " mm plus clearance) reaches past the cut face; it would break out.");
                    break;
                }
            }
            const double need_up = c.a.type == CutConnectorType::Dowel ? c.h / 2. : c.h;
            if (up < need_up + c.hc + 0.8)
                warnings.push_back(who + ": the upper piece is only " + mm(up) + " mm thick there; the pocket needs " + mm(need_up + c.hc) +
                                   " mm plus a wall.");
            if (c.a.type == CutConnectorType::Dowel && down < c.h / 2. + c.hc + 0.8)
                warnings.push_back(who + ": the lower piece is only " + mm(down) + " mm thick there; the dowel hole needs " +
                                   mm(c.h / 2. + c.hc) + " mm plus a wall.");
            conns.push_back(c);
        }
    }

    const std::set<long long> before = object_ids();
    const size_t pre_time = plater()->get_active_snapshot_time();
    plater()->take_snapshot("Cut by Plane (MCP)");

    const Transform3d rot = Transform3d(Eigen::Quaterniond::FromTwoVectors(Vec3d::UnitZ(), normal));
    const Vec3d       off = obj->instances[inst]->get_offset();
    int dowels = 0;
    if (!conns.empty()) {
        // As the Cut tool does: connector positions are plate directions relative to the instance's offset.
        obj->cut_connectors.clear();
        for (const Conn& c : conns) {
            // Bambu Studio deepens a connector hole by height_tolerance and then shifts it by half of that along
            // the normal (less 0.05 mm for plugs and snaps). A dowel's hole is two-sided: pass 2*clearance and
            // pre-shift it back so each half gets the clearance at its bottom (plus 0.05 a side, as each half also
            // reaches 0.05 past the cut face). A plug's pocket is one-sided:
            // pass clearance + 0.05 so the pocket ends up exactly clearance deeper than the peg.
            // A dowel's height is its whole length, centred on the plane (the Cut tool doubles its own half-length value).
            const bool dowel = c.a.type == CutConnectorType::Dowel;
            CutConnector cc(c.p - off, rot, float(c.d / 2.), float(c.h), float(c.c),
                            float(dowel ? 2. * c.hc + (c.hc > 0. ? 0.1 : 0.) : c.hc + (c.hc > 0. ? 0.05 : 0.)), c.a);
            if (dowel) {
                ++dowels;
                cc.pos -= normal * (0.5 * double(cc.height_tolerance));
            } else
                cc.pos += normal * 0.5 * double(cc.height);
            obj->cut_connectors.push_back(cc);
        }
        obj->apply_cut_connectors(_u8L("Connector"));
    }
    ModelObjectCutAttributes attributes = only_if(keep_upper, ModelObjectCutAttribute::KeepUpper) |
                                          only_if(keep_lower, ModelObjectCutAttribute::KeepLower) |
                                          only_if(as_parts, ModelObjectCutAttribute::CutToParts) |
                                          only_if(flip_upper, ModelObjectCutAttribute::PlaceOnCutUpper) |
                                          only_if(place_lower, ModelObjectCutAttribute::PlaceOnCutLower) |
                                          only_if(dowels > 0, ModelObjectCutAttribute::CreateDowels) |
                                          only_if(conns.empty() && obj->cut_id.id().invalid(), ModelObjectCutAttribute::InvalidateCutInfo);
    // Cut information (which pieces belong together), as the Cut tool keeps it.
    if (keep_upper && keep_lower && !attributes.has(ModelObjectCutAttribute::InvalidateCutInfo)) {
        if (obj->cut_id.id().invalid())
            obj->cut_id.init();
        const size_t extra = 1 + size_t(dowels);
        obj->cut_id.increase_check_sum(extra);
    }
    const CutObjectBase cut_id = obj->cut_id;

    const ModelObjectPtrs* result = nullptr;
    std::string failure;
    Cut cut(obj, inst, Geometry::translation_transform(point - off) * rot, attributes);
    cut.set_offset_for_two_part = true;
    try {
        result = &cut.perform_with_plane();
    } catch (const std::exception& e) {
        failure = e.what();
    }
    if (!result || result->empty()) {
        plater()->undo_redo_to(pre_time);
        return error("The cut failed" + (failure.empty() ? std::string(".") : ": " + failure) + " Nothing was changed.");
    }
    plater()->apply_cut_object_to_model(size_t(obj_idx), *result);
    for (ModelObject* o : plater()->model().objects)
        if (o->is_cut() && o->cut_id.has_same_id(cut_id) && !o->cut_id.is_equal(cut_id))
            o->cut_id.copy(cut_id);

    json res = {{"pieces", new_objects_json(before)},
                {"plane", {{"point_mm", vec_json(point)}, {"normal", vec_json(normal)}}}};
    json notes = json::array({"The original object is replaced by the pieces (new ids above). They may sit off the plate or touch: "
                              "arrange, or find_fit for each. undo restores the object."});
    if (!conns.empty())
        notes.push_back("Plugs are printed on the lower piece and leave a pocket in the upper one; dowels are separate objects, with "
                        "holes in both pieces. clearance widens the holes only.");
    for (const json& p : res["pieces"])
        if (p.contains("open_edges")) {
            warnings.push_back("Some pieces have open edges; Bambu Studio usually closes them when slicing, or repair with right-click > "
                               "Fix model.");
            break;
        }
    res["notes"] = notes;
    if (!warnings.empty())
        res["warnings"] = warnings;
    return res;
}

json tool_split_object(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    std::string into = "objects";
    arg_string(args, "into", into);
    if (into != "objects" && into != "parts")
        return error("into must be objects or parts.");
    ModelObject* obj  = plater()->model().objects[obj_idx];
    ObjectList*  list = wxGetApp().obj_list();
    if (!list || !list->GetModel())
        return error("The object list is not available.");

    if (into == "parts") {
        int vol = 0;
        if (!arg_int(args, "volume_index", vol) && obj->volumes.size() > 1)
            return error("The object has several parts; give volume_index (from get_object_settings) for the one to split.");
        if (vol < 0 || vol >= int(obj->volumes.size()))
            return error("volume_index must be 0 to " + std::to_string(obj->volumes.size() - 1) + ".");
        ModelVolume* v = obj->volumes[size_t(vol)];
        if (!v->is_model_part() || !v->is_splittable())
            return error("That part is one connected piece (or not a solid part); there is nothing to split.");
        const size_t before = obj->volumes.size();
        list->select_item([list, obj_idx, vol, obj]() {
            return obj->volumes.size() == 1 ? list->GetModel()->GetItemById(obj_idx) : list->GetModel()->GetItemByVolumeId(obj_idx, vol);
        });
        list->split(true);
        if (obj->volumes.size() <= before)
            return error("Bambu Studio did not split the part.");
        json parts = json::array();
        for (size_t i = 0; i < obj->volumes.size(); ++i)
            parts.push_back(part_json(obj, i));
        return {{"object", object_json(obj_idx)}, {"parts", parts},
                {"notes", json::array({"Part indexes have changed. undo reverts."})}};
    }

    bool splittable = false;
    for (const ModelVolume* v : obj->volumes)
        splittable |= v->is_model_part() && v->is_splittable();
    if (!splittable && obj->volumes.size() < 2)
        return error("The object is one connected piece; there is nothing to split.");
    const std::set<long long> before = object_ids();
    const bool one_part = obj->volumes.size() == 1;
    list->select_item([list, obj_idx]() { return list->GetModel()->GetItemById(obj_idx); });
    plater()->split_object(obj, true);
    json pieces = new_objects_json(before);
    if (pieces.empty())
        return error("Bambu Studio could not split the object (it is one connected piece).");
    // Bambu Studio splits a one-part object into parts first, as its own undo step.
    return {{"pieces", pieces},
            {"undo_steps", one_part ? 2 : 1},
            {"notes", json::array({std::string("The object is replaced by these objects, in place. Modifiers and negative parts are dropped, as "
                                               "in Bambu Studio's own split. To revert: undo with steps ") + (one_part ? "2." : "1.")})}};
}

// ---------------------------------------------------------------------------------------------
// Tools: text
// ---------------------------------------------------------------------------------------------

json tool_list_fonts(const json& args)
{
    std::string query;
    arg_string(args, "query", query);
    const std::string q = boost::algorithm::to_lower_copy(query);
    wxArrayString names = wxFontEnumerator::GetFacenames(wxFONTENCODING_SYSTEM, false);
    names.Sort();
    json out = json::array();
    int  matched = 0;
    for (const wxString& n : names) {
        const std::string s = into_u8(n);
        if (s.empty() || s[0] == '@' || (!q.empty() && boost::algorithm::to_lower_copy(s).find(q) == std::string::npos))
            continue;
        if (++matched <= 200)
            out.push_back(s);
    }
    json res = {{"fonts", out}, {"matched", matched}};
    if (matched > 200)
        res["note"] = "Only the first 200 are listed; narrow it down with query.";
    return res;
}

json tool_add_text(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string err;
    const int   obj_idx = resolve_object(args, err);
    if (obj_idx < 0)
        return error(err);
    if (plater()->model().objects[obj_idx]->is_cut())
        return error("Text cannot be added to a cut object over MCP (its parts can't be edited afterwards). Add the text "
                     "before cutting, or use Bambu Studio's Text tool on the cut piece.");
    GLGizmoText::McpTextParams tp;
    if (!arg_string(args, "text", tp.text) || tp.text.empty())
        return error("text is required (use \\n for a new line).");
    if (tp.text.size() > 500)
        return error("text is limited to 500 characters.");
    Vec3d position;
    if (!arg_vec3(args, "position", position))
        return error("position [x, y, z] on the surface is required (find_surface gives one, with its normal).");
    Vec3d n = Vec3d::UnitZ();
    arg_direction(args, "normal", n);
    double v = 0.;
    if (arg_number(args, "size", v)) tp.size = float(v);
    if (arg_number(args, "depth", v)) tp.depth = float(v);
    else tp.depth = 1.f;
    if (arg_number(args, "embed_depth", v)) tp.embed_depth = float(v);
    if (arg_number(args, "char_gap", v)) tp.char_gap = float(v);
    if (arg_number(args, "line_gap", v)) tp.line_gap = float(v);
    arg_number(args, "rotation", tp.rotation_deg);
    if (tp.size < 1.f || tp.size > 200.f || tp.depth < 0.1f || tp.depth > 50.f || tp.embed_depth < 0.f || tp.embed_depth > tp.depth + 20.f)
        return error("size must be 1 to 200 mm, depth 0.1 to 50 mm and embed_depth 0 or more.");
    if (tp.char_gap < -20.f || tp.char_gap > 200.f || tp.line_gap < -10.f || tp.line_gap > 10.f)
        return error("char_gap must be -20 to 200 and line_gap -10 to 10.");
    std::string align, surface = "surface";
    if (arg_string(args, "align", align)) {
        static const std::map<std::string, int> a = {{"left", int(FontProp::HorizontalAlign::left)},
                                                     {"center", int(FontProp::HorizontalAlign::center)},
                                                     {"right", int(FontProp::HorizontalAlign::right)}};
        const auto it = a.find(align);
        if (it == a.end())
            return error("align must be left, center or right.");
        tp.align = it->second;
    }
    arg_string(args, "surface", surface);
    static const std::map<std::string, TextInfo::TextType> types = {{"flat", TextInfo::TextType::HORIZONAL},
                                                                    {"surface", TextInfo::TextType::SURFACE},
                                                                    {"surface_horizontal", TextInfo::TextType::SURFACE_HORIZONAL},
                                                                    {"per_character", TextInfo::TextType::SURFACE_CHAR}};
    const auto st = types.find(surface);
    if (st == types.end())
        return error("surface must be flat, surface, surface_horizontal or per_character.");
    tp.surface_type = int(st->second);
    if (arg_string(args, "font", tp.font) && !wxFontEnumerator::IsValidFacename(wxString::FromUTF8(tp.font.c_str())))
        return error("The font '" + tp.font + "' is not installed. See list_fonts.");
    tp.bold   = arg_bool(args, "bold", false);
    tp.italic = arg_bool(args, "italic", false);
    const bool engrave = arg_bool(args, "engrave", false);
    if (engrave) {
        // The Text tool's thickness is the height above the surface and embed_depth adds to it below: sink it by
        // depth and leave 0.2 mm above, so the cut goes cleanly through the surface.
        tp.embed_depth = tp.depth;
        tp.depth       = 0.2f;
    }

    // The solid part the point is on.
    ModelObject* obj  = plater()->model().objects[obj_idx];
    const int    inst = instance_at(obj, position);
    int          vol  = -1;
    for (const RayHit& h : cast_line(obj, position, -n, inst))
        if (h.enters && std::abs(h.t) < 0.5) {
            vol = h.volume;
            break;
        }
    if (vol < 0)
        return error("position is not on the object's surface facing normal (within 0.5 mm). Take both from find_surface.");

    GLCanvas3D* canvas = plater()->get_view3D_canvas3D();
    auto*       gizmo  = canvas ? dynamic_cast<GLGizmoText*>(canvas->get_gizmos_manager().get_gizmo(GLGizmosManager::Text)) : nullptr;
    if (!gizmo)
        return error("Bambu Studio's Text tool is not available.");
    if (!gizmo->mcp_create_text(obj_idx, inst, vol, position, n, tp, err))
        return error(err);
    json notes = json::array({"Bambu Studio's Text tool makes the text in the background and then opens on it (list_plates shows "
                              "'busy' until it is done). It is a real text part named text_shape: the user can edit words, font "
                              "and size in the Text tool. The next add_text closes the Text tool first.",
                              "Undo takes two steps for a new text.",
                              "size is the font size: capital letters come out about 0.74 x size tall. The total thickness is "
                              "depth + embed_depth. Long text can run past the edge of the face; check the part's size.",
                              "The new text part gets filament 1 of its own, so it will not follow a later change of the object's filament. "
                              "To print it in another colour, or to make it follow the object (filament 0): edit_part with filament "
                              "(volume_index from get_object_settings)."});
    if (engrave)
        notes.push_back("Engraving: the text reaches " + std::to_string(tp.embed_depth).substr(0, 4) + " mm into the surface. Once it "
                        "is made, change its type to negative_volume with edit_part to cut it into the part.");
    else
        notes.push_back("It is raised. To engrave, add it with engrave true (or embed_depth equal to depth) and then make it a "
                        "negative_volume with edit_part; a raised text made negative only cuts air.");
    return {{"status", "creating"}, {"object", object_json(obj_idx)}, {"undo_steps", 2}, {"notes", notes}};
}

// ---------------------------------------------------------------------------------------------
// Tools: filament presets
// ---------------------------------------------------------------------------------------------

// Keys that identify a preset or tie it to printers; never edited here.
bool filament_identity_key(const std::string& key)
{
    static const std::set<std::string> keys = {"filament_settings_id", "inherits", "compatible_printers", "compatible_printers_condition",
                                               "compatible_prints", "compatible_prints_condition", "filament_id", "setting_id",
                                               "filament_extruder_variant", "version", "from", "name", "instantiation"};
    return keys.count(key) > 0;
}

// Text settings that may be edited: the filament's G-code and notes.
bool filament_text_key(const std::string& key, const ConfigOptionDef* def)
{
    if (!def || (def->type != coString && def->type != coStrings))
        return false;
    return key.find("gcode") != std::string::npos || key == "filament_notes";
}

// The filament preset a call is about: by name, or the one a slot uses.
const Preset* target_filament_preset(const json& args, int& slot, std::string& err)
{
    PresetBundle& bundle = *wxGetApp().preset_bundle;
    slot = 0;
    std::string name;
    if (arg_string(args, "name", name) && !name.empty()) {
        const Preset* p = bundle.filaments.find_preset(name, false, true);
        if (!p || p->name != name) {
            err = "No filament preset is named exactly '" + name + "'. Use list_presets type filament.";
            return nullptr;
        }
        return p;
    }
    slot = 1;
    arg_int(args, "filament_slot", slot);
    if (slot < 1 || slot > int(bundle.filament_presets.size())) {
        err = "filament_slot must be 1 to " + std::to_string(bundle.filament_presets.size()) + " (or give name).";
        return nullptr;
    }
    const Preset* p = bundle.filaments.find_preset(bundle.filament_presets[size_t(slot - 1)], false, true);
    if (!p) {
        err = "Slot " + std::to_string(slot) + "'s filament preset was not found.";
        return nullptr;
    }
    return p;
}

json filament_preset_json(const Preset& p)
{
    PresetBundle& bundle = *wxGetApp().preset_bundle;
    json slots = json::array();
    for (size_t i = 0; i < bundle.filament_presets.size(); ++i)
        if (bundle.filament_presets[i] == p.name)
            slots.push_back(int(i + 1));
    return {{"name", p.name},
            {"kind", p.is_system ? "system" : p.is_default ? "default" : p.is_project_embedded ? "project" : "user"},
            {"inherits", p.inherits()},
            {"compatible_with_printer", p.is_compatible},
            {"used_by_slots", slots}};
}

json option_value_json(const DynamicPrintConfig& cfg, const std::string& key)
{
    const ConfigOption* opt = cfg.option(key);
    if (!opt)
        return nullptr;
    if (opt->type() == coString)
        return static_cast<const ConfigOptionString*>(opt)->value;
    if (opt->type() == coStrings) {
        const auto& v = static_cast<const ConfigOptionStrings*>(opt)->values;
        if (v.size() == 1)
            return v.front();
        return v;
    }
    return cfg.opt_serialize(key);
}

json tool_get_filament_params(const json& args)
{
    std::string   err;
    int           slot = 0;
    const Preset* p    = target_filament_preset(args, slot, err);
    if (!p)
        return error(err);
    PresetBundle&             bundle = *wxGetApp().preset_bundle;
    const DynamicPrintConfig& cfg    = p->config;
    json values = json::object();
    if (args.contains("keys") && args["keys"].is_array()) {
        for (const json& k : args["keys"])
            if (k.is_string())
                values[k.get<std::string>()] = cfg.has(k.get<std::string>()) ? option_value_json(cfg, k.get<std::string>()) : json("(not a filament setting)");
    } else {
        // What the preset changes from its parent, its G-code, and the settings most often tuned.
        static const std::vector<std::string> common = {"filament_flow_ratio", "nozzle_temperature", "nozzle_temperature_initial_layer",
                                                        "hot_plate_temp", "textured_plate_temp", "cool_plate_temp", "eng_plate_temp",
                                                        "filament_max_volumetric_speed", "pressure_advance", "enable_pressure_advance",
                                                        "fan_min_speed", "fan_max_speed", "filament_retraction_length",
                                                        "filament_retraction_speed", "filament_density", "filament_cost"};
        for (const auto& k : common)
            if (cfg.has(k))
                values[k] = option_value_json(cfg, k);
        for (const std::string& k : cfg.keys())
            if (filament_text_key(k, print_config_def.get(k)))
                values[k] = option_value_json(cfg, k);
        if (const Preset* parent = bundle.filaments.get_preset_parent(*p); parent && parent != p) {
            json changed = json::object();
            for (const std::string& k : cfg.keys())
                if (!filament_identity_key(k) && parent->config.has(k) && parent->config.opt_serialize(k) != cfg.opt_serialize(k))
                    changed[k] = {{"value", option_value_json(cfg, k)}, {"parent", option_value_json(parent->config, k)}};
            values["changed_from_parent"] = changed;
        }
    }
    json res = {{"preset", filament_preset_json(*p)}, {"values", values}};
    if (slot > 0)
        res["filament_slot"] = slot;
    return res;
}

// A short, line-based account of how a text setting changes.
json text_change_json(const std::string& before, const std::string& after)
{
    std::vector<std::string> a, b;
    boost::split(a, before, boost::is_any_of("\n"));
    boost::split(b, after, boost::is_any_of("\n"));
    json lines = json::array();
    if (a.size() == b.size()) {
        for (size_t i = 0; i < a.size(); ++i)
            if (a[i] != b[i])
                lines.push_back({{"line", int(i + 1)}, {"before", a[i]}, {"after", b[i]}});
        return {{"changed_lines", lines}};
    }
    return {{"before", before}, {"after", after}};
}

std::string change_token(const std::string& target, const std::string& save_name, const DynamicPrintConfig& cfg, const std::set<std::string>& keys)
{
    std::string s = target + '\x1f' + save_name;
    for (const auto& k : keys)
        s += '\x1f' + k + '=' + cfg.opt_serialize(k);
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long) std::hash<std::string>{}(s));
    return buf;
}

json tool_set_filament_params(const json& args)
{
    if (jobs_busy())
        return error(BUSY_MSG);
    std::string   err;
    int           slot = 0;
    const Preset* target = target_filament_preset(args, slot, err);
    if (!target)
        return error(err);
    PresetBundle&     bundle = *wxGetApp().preset_bundle;
    PresetCollection& coll   = bundle.filaments;

    std::string action = "preview";
    arg_string(args, "action", action);
    if (action != "preview" && action != "save" && action != "save_as")
        return error("action must be preview (default), save (overwrite this user preset) or save_as (a new user preset).");
    std::string save_name = target->name;
    std::string new_name;
    arg_string(args, "new_name", new_name);
    if (action == "save_as" && new_name.empty())
        return error("save_as needs new_name (give the same new_name in the preview, so its token matches).");
    if (!new_name.empty() && action != "save") {
        save_name = new_name; // a preview with new_name is the preview of that save_as
        if (const Preset* existing = coll.find_preset(save_name, false, true); existing && existing->name == save_name)
            return error("A filament preset named '" + save_name + "' already exists; pick another name, or edit that one with action save.");
    } else if (action == "save" && !target->is_user()) {
        return error("'" + target->name + "' is a " + std::string(target->is_system ? "Bambu system" : target->is_default ? "default" : "project-embedded") +
                     " preset and cannot be overwritten. Use action save_as with new_name to make a user preset from it.");
    }

    DynamicPrintConfig cfg = target->config;
    json changes = json::object();
    json errors  = json::object();
    std::set<std::string> touched;

    if (args.contains("params")) {
        if (!args["params"].is_object())
            return error("params must be an object of setting: value.");
        for (auto it = args["params"].begin(); it != args["params"].end(); ++it) {
            const std::string&     key = it.key();
            const ConfigOptionDef* def = print_config_def.get(key);
            ConfigOption*          opt = cfg.option(key);
            if (!def || !opt) {
                errors[key] = "not a setting of this filament preset";
                continue;
            }
            if (filament_identity_key(key)) {
                errors[key] = "identifies the preset or its printers; not changed here";
                continue;
            }
            if (filament_text_key(key, def)) {
                if (!it.value().is_string()) {
                    errors[key] = "give the whole text as a string (or use replace to fix part of it)";
                    continue;
                }
                const std::string text = it.value().get<std::string>();
                if (opt->type() == coString)
                    static_cast<ConfigOptionString*>(opt)->value = text;
                else
                    for (auto& v : static_cast<ConfigOptionStrings*>(opt)->values)
                        v = text;
                touched.insert(key);
                continue;
            }
            if (!settable_type(def->type)) {
                errors[key] = "this kind of setting cannot be changed over MCP";
                continue;
            }
            std::string text;
            if (!to_config_text(it.value(), text)) {
                errors[key] = "value must be a number, true/false, an enum name or an array of those";
                continue;
            }
            // One value for a per-nozzle (vector) setting means the same value for every entry.
            const auto* vec = dynamic_cast<const ConfigOptionVectorBase*>(opt);
            if (vec && !it.value().is_array() && vec->size() > 1) {
                std::vector<std::string> same(vec->size(), text);
                text = boost::algorithm::join(same, ",");
            }
            std::unique_ptr<ConfigOption> cand(opt->clone());
            bool ok = false;
            try {
                ok = cand->deserialize(text);
            } catch (...) {
                ok = false;
            }
            if (!ok) {
                errors[key] = "invalid value for this setting";
                continue;
            }
            if (const auto* cv = dynamic_cast<const ConfigOptionVectorBase*>(cand.get()); cv && vec && cv->size() != vec->size()) {
                errors[key] = "give " + std::to_string(vec->size()) + " values (one per nozzle variant) or one for all";
                continue;
            }
            bool in = in_range(cand.get(), def);
            if (const auto* f = dynamic_cast<const ConfigOptionFloats*>(cand.get()))
                for (double d : f->values)
                    in = in && d >= def->min && d <= def->max;
            if (const auto* n = dynamic_cast<const ConfigOptionInts*>(cand.get()))
                for (int d : n->values)
                    in = in && d >= def->min && d <= def->max;
            if (!in) {
                errors[key] = "out of range (" + std::to_string(def->min) + " to " + std::to_string(def->max) + ")";
                continue;
            }
            opt->set(cand.get());
            touched.insert(key);
        }
    }

    // Find-and-replace in text settings, for fixing a typo without retyping the G-code.
    if (args.contains("replace")) {
        if (!args["replace"].is_array())
            return error("replace must be a list of {key, find, with}.");
        for (const json& r : args["replace"]) {
            const std::string key  = r.value("key", "");
            const std::string find = r.value("find", "");
            const std::string with = r.value("with", "");
            const ConfigOptionDef* def = print_config_def.get(key);
            ConfigOption*          opt = cfg.option(key);
            if (!opt || !filament_text_key(key, def)) {
                errors["replace:" + key] = "replace works on this preset's G-code and notes settings only";
                continue;
            }
            if (find.empty()) {
                errors["replace:" + key] = "find is empty";
                continue;
            }
            int count = 0;
            auto fix = [&](std::string& s) {
                for (size_t pos = s.find(find); pos != std::string::npos; pos = s.find(find, pos + with.size())) {
                    s.replace(pos, find.size(), with);
                    ++count;
                }
            };
            if (opt->type() == coString)
                fix(static_cast<ConfigOptionString*>(opt)->value);
            else
                for (auto& v : static_cast<ConfigOptionStrings*>(opt)->values)
                    fix(v);
            if (count == 0)
                errors["replace:" + key] = "'" + find + "' does not occur in " + key;
            else
                touched.insert(key);
        }
    }

    for (const auto& key : touched) {
        if (target->config.opt_serialize(key) == cfg.opt_serialize(key))
            continue;
        const ConfigOptionDef* def = print_config_def.get(key);
        if (filament_text_key(key, def)) {
            const json b = option_value_json(target->config, key), a = option_value_json(cfg, key);
            changes[key] = text_change_json(b.is_string() ? b.get<std::string>() : b.dump(), a.is_string() ? a.get<std::string>() : a.dump());
        } else
            changes[key] = {{"before", target->config.opt_serialize(key)}, {"after", cfg.opt_serialize(key)}};
    }
    std::set<std::string> changed_keys;
    for (auto it = changes.begin(); it != changes.end(); ++it)
        changed_keys.insert(it.key());
    if (changed_keys.empty() && action != "save_as")
        return {{"preset", filament_preset_json(*target)}, {"changes", changes}, {"errors", errors},
                {"note", "Nothing would change."}};

    const std::string token = change_token(target->name, save_name, cfg, changed_keys);
    json res = {{"preset", filament_preset_json(*target)}, {"changes", changes}};
    if (!errors.empty())
        res["errors"] = errors;

    if (action == "preview") {
        res["confirm_token"] = token;
        res["note"] = new_name.empty()
            ? "Nothing was saved. Show these changes to the user; if they agree, call again with the same changes, action save "
              "(overwrite '" + target->name + "', allowed for user presets only) and confirm_token. To save as a new preset "
              "instead, preview again with new_name, then save_as with that new_name and the token."
            : "Nothing was saved. Show these changes to the user; if they agree, call again with the same changes, action "
              "save_as, new_name '" + new_name + "' and confirm_token.";
        return res;
    }

    std::string given;
    if (!arg_string(args, "confirm_token", given) || given != token)
        return error("confirm_token is missing or does not match these changes. Preview them (action preview), show them to the "
                     "user, then save with the token the preview returned.");
    if (!errors.empty())
        return error("Some changes were rejected (see a preview); nothing was saved. Fix or drop them first.");
    if (coll.current_is_dirty())
        return error("The Filament settings tab has unsaved changes to '" + coll.get_edited_preset().name +
                     "'. Save or discard them in Bambu Studio first; nothing was saved.");

    // Save as Bambu Studio's own Save does (only the difference from a system parent is written, and the
    // cloud sync is told), then give the Filament tab back the preset it had selected.
    const std::string prev     = coll.get_selected_preset_name();
    const bool        existing = action == "save";
    Preset            candidate = *target;
    candidate.config = cfg;
    coll.save_current_preset(save_name, false, false, &candidate);
    Preset* saved = coll.find_preset(save_name, false, true);
    if (!saved || saved->name != save_name)
        return error("Bambu Studio did not save the preset.");
    saved->sync_info = existing ? "update" : "create";
    if (!existing && wxGetApp().is_user_login() && wxGetApp().getAgent())
        saved->user_id = wxGetApp().getAgent()->get_user_id();
    saved->save_info();
    coll.select_preset_by_name(prev, true);
    bundle.update_compatible(PresetSelectCompatibleType::Never);
    if (Tab* tab = wxGetApp().get_tab(Preset::TYPE_FILAMENT)) {
        tab->load_current_preset();
        tab->update_tab_ui(true);
    }

    json reassigned = json::array();
    if (action == "save_as" && slot > 0 && arg_bool(args, "use_in_slot", true) && apply_filament_slot(size_t(slot - 1), save_name))
        reassigned.push_back(slot);
    // Slots using the preset pick up the saved values.
    for (size_t i = 0; i < bundle.filament_presets.size(); ++i)
        if (bundle.filament_presets[i] == save_name && !(reassigned.size() && int(i + 1) == slot))
            plater()->on_filament_change(i);
    plater()->sidebar().update_presets(Preset::TYPE_FILAMENT);

    res["saved"] = filament_preset_json(*saved);
    if (!reassigned.empty())
        res["now_used_by_slot"] = slot;
    res["note"] = existing ? "Saved over the user preset; Bambu Studio syncs it to the Bambu cloud if you are signed in. Slice again to use it."
                           : "Saved as a new user preset; Bambu Studio syncs it to the Bambu cloud if you are signed in. Slice again to use it.";
    return res;
}

// ---------------------------------------------------------------------------------------------
// Definitions
// ---------------------------------------------------------------------------------------------

json schema(json properties, std::vector<std::string> required = {})
{
    json s = {{"type", "object"}, {"properties", properties}};
    if (!required.empty())
        s["required"] = required;
    return s;
}

const json k_plate = {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index (0-based). Default: the current plate."}};
const json k_object_index = {{"type", "integer"}, {"minimum", 0}, {"description", "Object index (0-based), as in list_objects."}};
const json k_object_name = {{"type", "string"}, {"description", "Alternative to object_index (exact name)."}};
const json k_object_id = {{"type", "integer"}, {"minimum", 1}, {"description", "Stable object id from list_objects. Preferred: unlike "
                                                                              "the index, it does not change when objects are added, deleted or arranged."}};
const json k_overwrite = {{"type", "boolean"}, {"description", "Replace an existing file. Default false."}};

struct ToolEntry
{
    const char* name;
    ToolFn      fn;
};

const std::vector<ToolEntry>& entries()
{
    static const std::vector<ToolEntry> e = {
        {"list_plates", &tool_list_plates},
        {"list_objects", &tool_list_objects},
        {"select_plate", &tool_select_plate},
        {"add_plate", &tool_add_plate},
        {"delete_plate", &tool_delete_plate},
        {"move_object", &tool_move_object},
        {"delete_object", &tool_delete_object},
        {"arrange", &tool_arrange},
        {"get_slice_result", &tool_get_slice_result},
        {"get_warnings", &tool_get_warnings},
        {"list_presets", &tool_list_presets},
        {"select_preset", &tool_select_preset},
        {"get_filament_params", &tool_get_filament_params},
        {"set_filament_params", &tool_set_filament_params},
        {"get_object_settings", &tool_get_object_settings},
        {"set_object_settings", &tool_set_object_settings},
        {"open_project", &tool_open_project},
        {"save_project", &tool_save_project},
        {"export_gcode", &tool_export_gcode},
        {"render_plate", &tool_render_plate},
        {"add_part", &tool_add_part},
        {"add_hole", &tool_add_hole},
        {"find_surface", &tool_find_surface},
        {"edit_part", &tool_edit_part},
        {"delete_part", &tool_delete_part},
        {"undo", &tool_undo},
        {"rotate_object", &tool_rotate_object},
        {"lay_flat", &tool_lay_flat},
        {"auto_orient", &tool_auto_orient},
        {"scale_object", &tool_scale_object},
        {"find_fit", &tool_find_fit},
        {"cut_object", &tool_cut_object},
        {"split_object", &tool_split_object},
        {"add_text", &tool_add_text},
        {"list_fonts", &tool_list_fonts},
    };
    return e;
}

} // namespace

void append_tool_definitions(json& tools)
{
    const json none = schema(json::object());
    auto add = [&tools](const char* name, const std::string& description, json input) {
        tools.push_back({{"name", name}, {"description", description}, {"inputSchema", std::move(input)}});
    };

    add("list_plates", "Lists the plates: objects fully on each (and objects_over_edge for ones crossing its edge), whether it has a "
                       "valid slice, name and lock state, plus the current plate and how many objects are not fully on any plate. "
                       "Shows 'busy' while Bambu Studio is arranging.", none);
    add("list_objects", "Compact list of objects: id (stable; prefer it), index (changes when objects are added, deleted or arranged), name, plate (-1 = on no plate), size in mm, parts, filament slot "
                        "(0 = inherited) and how many settings the object overrides. Filter by plate_index.",
        schema({{"plate_index", {{"type", "integer"}, {"minimum", -1}, {"description", "Only objects on this plate (-1 = on no plate)."}}}}));
    add("select_plate", "Makes a plate the current one, as clicking it does. slice_project, get_slice_status and the GUI then work on it.",
        schema({{"plate_index", k_plate}}, {"plate_index"}));
    add("add_plate", "Adds an empty plate at the end. Undoable.", none);
    add("delete_plate", "Deletes a plate. Refused when it holds objects unless delete_objects is true; those objects are deleted with "
                        "it (one undo step). Refused while a job such as arranging runs.",
        schema({{"plate_index", k_plate}, {"delete_objects", {{"type", "boolean"}}}}, {"plate_index"}));
    add("move_object", "Moves an object (all its instances) onto a plate, then arranges that plate unless arrange is false. Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name}, {"plate_index", k_plate},
                {"arrange", {{"type", "boolean"}, {"description", "Arrange the target plate afterwards. Default true."}}}},
               {"plate_index"}));
    add("delete_object", "Deletes one object. Undoable. Indexes of later objects shift down by one.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name}}));
    add("arrange", "Arranges objects like the Arrange button. scope 'all' (default) re-packs every unlocked object across the plates: "
                   "it may fill fewer plates and remove emptied ones, or add plates; 'plate' arranges one plate. Runs in the background: check list_plates for 'busy'.",
        schema({{"scope", {{"type", "string"}, {"enum", {"all", "plate"}}}}, {"plate_index", k_plate}}));
    add("get_slice_result", "Results of a sliced plate: print time, layers, total grams, grams and meters per filament slot (split into "
                            "model, support, prime tower and flush), grams by feature (walls, infill, gap fill, support...), filament "
                            "changes, and the slicer's warnings and notifications.",
        schema({{"plate_index", k_plate}}));
    add("get_warnings", "Everything Bambu Studio warns about for a plate: the notifications it shows (including slicing warnings such as "
                        "floating regions), objects partly outside the plate or taller than the printer (named), and the slicer's "
                        "warnings when the plate is sliced. Use it when slicing is refused or before printing.",
        schema({{"plate_index", k_plate}}));
    add("list_presets", "Lists installed presets of one type, compatible with the current printer unless include_incompatible. "
                        "query matches all words in the name. Also returns the selected printer, process and filament presets.",
        schema({{"type", {{"type", "string"}, {"enum", {"printer", "process", "filament"}}}},
                {"query", {{"type", "string"}}},
                {"include_incompatible", {{"type", "boolean"}}},
                {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 500}}}},
               {"type"}));
    add("select_preset", "Selects a printer or process preset, or the filament preset of one slot (filament_slot, 1-based). Use the exact "
                         "name from list_presets. Replies with what is selected afterwards, and under also_changed anything that changed "
                         "with it (a printer change can change the process and filament presets). Unsaved preset edits may make Bambu "
                         "Studio ask a question, which is answered 'no'.",
        schema({{"type", {{"type", "string"}, {"enum", {"printer", "process", "filament"}}}},
                {"name", {{"type", "string"}}},
                {"filament_slot", {{"type", "integer"}, {"minimum", 1}}}},
               {"type", "name"}));
    add("get_object_settings", "Settings one object (or one of its parts, by volume_index) overrides, with the process value next to each, "
                               "and the object's parts with their type (part, modifier, negative_volume, support_blocker, support_enforcer), center and size in plate mm.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name}, {"volume_index", {{"type", "integer"}, {"minimum", 0}}}}));
    add("set_object_settings", "Overrides process settings for one object or one part (modifiers included), like the object list's "
                               "settings: walls, infill, top/bottom layers, supports, speeds and other per-object keys. remove lists keys "
                               "that go back to the process value. Values are checked per key; rejected ones are listed under errors. Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"volume_index", {{"type", "integer"}, {"minimum", 0}, {"description", "Part within the object; omit for the whole object."}}},
                {"params", {{"type", "object"}, {"description", "e.g. {\"wall_loops\": 4, \"sparse_infill_density\": \"30%\", \"enable_support\": true}"}}},
                {"remove", {{"type", "array"}, {"items", {{"type", "string"}}}}}}));
    add("open_project", "Opens a .3mf project with its plates, per-plate settings and presets, as File > Open Project does. Refused while "
                        "there are unsaved changes unless discard_unsaved is true; ask the user before discarding. Prompts are answered "
                        "'no' and listed. A 'Modified G-codes' or 'Customized Preset' prompt is only a warning: the project's custom "
                        "G-code is loaded anyway, so tell the user about it.",
        schema({{"file_path", {{"type", "string"}, {"description", "Absolute path to a local .3mf."}}},
                {"discard_unsaved", {{"type", "boolean"}}}},
               {"file_path"}));
    add("save_project", "Saves the project as .3mf: to its current file, or to file_path (which then becomes the project file unless copy "
                        "is true).",
        schema({{"file_path", {{"type", "string"}}}, {"copy", {{"type", "boolean"}}}, {"overwrite", k_overwrite}}));
    add("export_gcode", "Writes a sliced plate's G-code to file_path: .gcode for plain G-code, .gcode.3mf for the sliced file printers "
                        "and Bambu Studio open.",
        schema({{"plate_index", k_plate}, {"file_path", {{"type", "string"}}}, {"overwrite", k_overwrite}}, {"file_path"}));
    add("render_plate", "Renders a plate's objects as a PNG (iso, top, front, rear, left, right, bottom or top_front view). Returned as an "
                        "image, or written to file_path (.png).",
        schema({{"plate_index", k_plate},
                {"view", {{"type", "string"}, {"enum", {"iso", "top", "front", "rear", "left", "right", "bottom", "top_front"}}}},
                {"size", {{"type", "integer"}, {"minimum", 128}, {"maximum", 1024}}},
                {"file_path", {{"type", "string"}}},
                {"overwrite", k_overwrite}}));

    const json k_vec3 = {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}};
    const json k_dir  = {{"description", "down, up, +x, -x, +y, -y, +z, -z, or a vector [x, y, z]."}};
    add("add_part", "Adds a primitive (box, cylinder, cone or sphere) to an object as a modifier, support_blocker, support_enforcer, "
                    "negative_volume or extra part, like right-click > Add modifier. Positions and sizes are plate millimetres; center "
                    "defaults to the object's center. Orient it with rotation [x, y, z] degrees or axis (the shape's height axis). "
                    "settings (modifier or part only) takes the same keys as set_object_settings, e.g. {\"sparse_infill_density\": "
                    "\"50%\", \"wall_loops\": 4}. A support_blocker stops supports where it overlaps; size it around the area. Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"type", {{"type", "string"}, {"enum", {"modifier", "support_blocker", "support_enforcer", "negative_volume", "part"}}}},
                {"shape", {{"type", "string"}, {"enum", {"box", "cylinder", "cone", "sphere"}}}},
                {"size", k_vec3}, {"diameter", {{"type", "number"}}}, {"height", {{"type", "number"}}},
                {"center", k_vec3}, {"rotation", k_vec3}, {"axis", k_dir},
                {"name", {{"type", "string"}}}, {"settings", {{"type", "object"}}}},
               {"type"}));
    add("find_surface", "Casts a line through an object and returns where it crosses the object's surfaces (position, normal, entering "
                        "or exiting) and the solid spans with their thickness. The line goes through point (default: the object's "
                        "center) along direction (default down). Use it to find a face to put a hole or modifier on, or to measure "
                        "wall thickness. Also returns the object's bounding box.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"point", k_vec3}, {"direction", k_dir},
                {"instance", {{"type", "integer"}, {"minimum", 0}, {"description", "Which instance (default: the one at point, else 0)."}}}}));
    add("add_hole", "Cuts a hole into an object with negative parts: a magnet pocket, a screw or bolt hole, a nut trap (shape hex, "
                    "diameter across flats) and optional counterbore {diameter, depth} or 90 degree countersink {diameter}. position "
                    "is the point on the surface where the hole opens (from find_surface); direction points into the part (default "
                    "down); on any instance of the object. Give depth, or through: true. Add your own clearance to diameter (e.g. +0.2 mm for a press-fit magnet). "
                    "Warns when the hole breaks through or leaves less than 0.8 mm. Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"position", k_vec3}, {"direction", k_dir},
                {"diameter", {{"type", "number"}, {"exclusiveMinimum", 0}}}, {"depth", {{"type", "number"}, {"exclusiveMinimum", 0}}},
                {"through", {{"type", "boolean"}}}, {"shape", {{"type", "string"}, {"enum", {"round", "hex"}}}},
                {"counterbore", {{"type", "object"}}}, {"countersink", {{"type", "object"}}}},
               {"position", "diameter"}));
    add("edit_part", "Changes one part of an object (volume_index from get_object_settings): center or move [dx, dy, dz] in plate mm, "
                     "rotate [x, y, z] degrees about its center, size [x, y, z] mm, name, type (modifier, support_blocker, "
                     "support_enforcer, negative_volume, part), or filament (the filament number it prints with, e.g. text "
                     "in another colour; 0 = the object's own). Other settings are changed with set_object_settings and "
                     "volume_index. Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"volume_index", {{"type", "integer"}, {"minimum", 0}}},
                {"center", k_vec3}, {"move", k_vec3}, {"rotate", k_vec3}, {"size", k_vec3},
                {"name", {{"type", "string"}}},
                {"type", {{"type", "string"}, {"enum", {"modifier", "support_blocker", "support_enforcer", "negative_volume", "part"}}}},
                {"filament", {{"type", "integer"}, {"minimum", 0}}}},
               {"volume_index"}));
    add("delete_part", "Deletes one part, modifier, blocker or negative part of an object (volume_index from get_object_settings). "
                       "The last solid part cannot be deleted. Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"volume_index", {{"type", "integer"}, {"minimum", 0}}}},
               {"volume_index"}));
    add("undo", "Undoes (or with action redo, redoes) the last steps in Bambu Studio's undo history, MCP changes and the user's own "
                "alike. Replies with the names of the steps.",
        schema({{"action", {{"type", "string"}, {"enum", {"undo", "redo"}}}}, {"steps", {{"type", "integer"}, {"minimum", 1}, {"maximum", 20}}}}));

    const json k_inst = {{"type", "integer"}, {"minimum", 0}, {"description", "Only this instance; default all instances of the object."}};
    add("rotate_object", "Rotates an object by rotation [x, y, z] degrees about the plate axes (applied x, then y, then z), keeps it "
                         "where it was on the plate and puts it back on the bed. Tilting about x or y prints it at an angle (usually "
                         "with supports). Replies with each instance's rotation, size and any plate problems. Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"rotation", k_vec3}, {"instance", k_inst}},
               {"rotation"}));
    add("lay_flat", "Lays an object on a face, like the Lay on face tool. Without face_direction it uses the largest flat face of "
                    "the part's convex hull (what it can rest on); candidate picks another from the faces list in the reply. "
                    "face_direction is the outward direction of the face that should go down, in plate axes (e.g. a normal from "
                    "find_surface). Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"face_direction", k_dir}, {"candidate", {{"type", "integer"}, {"minimum", 0}}}, {"instance", k_inst}}));
    add("auto_orient", "Runs Bambu Studio's auto-orient (least overhang) on one object, or on every object of a plate when no "
                       "object is given. Runs in the background: list_plates shows 'busy'. Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name}, {"plate_index", k_plate}}));
    add("scale_object", "Scales an object: factor (uniform; 1.5 = 150%) or factors [x, y, z] along the object's own axes, "
                        "multiplying its current scale. Keeps it in place on the bed. Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"factor", {{"type", "number"}, {"exclusiveMinimum", 0}}}, {"factors", k_vec3}, {"instance", k_inst}}));
    add("find_fit", "Checks whether an object fits on a plate and finds a way to make a large part fit: it tries the current "
                    "orientation and tipped onto each side, each turned about z (diagonal placement), against the plate size less "
                    "margin_mm (default 3, room for a brim or skirt) and the printable height. With apply true it rotates the "
                    "object to the best fitting option and centres it on the plate (undoable). If nothing fits it says how much to "
                    "scale it down.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"plate_index", k_plate}, {"instance", {{"type", "integer"}, {"minimum", 0}}},
                {"margin_mm", {{"type", "number"}, {"minimum", 0}, {"maximum", 50}}}, {"apply", {{"type", "boolean"}}}}));
    add("cut_object", "Cuts an object with a plane, like the Cut tool: at height (mm above the bed, horizontal), or through point "
                      "[x, y, z] with normal (default up; the upper piece is on the side the normal points to). keep both (default), "
                      "upper or lower. flip_upper (default true) lays the upper piece on its cut face (false keeps it upright as it was); place_lower_on_cut lays the "
                      "lower one on its cut face (for slanted cuts). as_parts keeps both halves as parts of one object. connectors "
                      "(needs keep both) joins the pieces: [{type plug|dowel|snap, shape circle|square|hexagon|triangle, style "
                      "prism|frustum (frustum is a cone), position [x, y, z] on the cut face (default: point), diameter (default 5; across "
                      "the corners for square, hexagon and triangle), depth (plug height, or the dowel's whole length centred on the "
                      "cut; default 5 / 10), clearance (mm added to the hole radius, default 0.1), depth_clearance (mm extra at the "
                      "bottom of each hole, default 0.2)}]. Plugs are printed on the lower piece, with the pocket in the upper one. Warns when a connector is near the edge or too deep for the piece. Replaces the object with the pieces; undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"height", {{"type", "number"}}}, {"point", k_vec3}, {"normal", k_dir},
                {"keep", {{"type", "string"}, {"enum", {"both", "upper", "lower"}}}},
                {"flip_upper", {{"type", "boolean"}}}, {"place_lower_on_cut", {{"type", "boolean"}}}, {"as_parts", {{"type", "boolean"}}},
                {"connectors", {{"type", "array"}, {"items", {{"type", "object"}}}, {"maxItems", 20}}},
                {"instance", {{"type", "integer"}, {"minimum", 0}, {"description", "Instance the plane is placed on (default 0)."}}},
                {"allow_paint_loss", {{"type", "boolean"}}}}));
    add("split_object", "Splits an object into its separate (unconnected) pieces, like Split to objects, or into parts of the same "
                        "object (into: parts; volume_index picks the part when there are several). Undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"into", {{"type", "string"}, {"enum", {"objects", "parts"}}}}, {"volume_index", {{"type", "integer"}, {"minimum", 0}}}}));
    add("add_text", "Adds text with Bambu Studio's own Text tool, so it stays editable there: one or more lines (\\n), at "
                    "position on the object's surface with normal its outward direction (both from find_surface; normal defaults "
                    "to up). size is the font size (mm, default 10; capitals are about 0.74 x size tall), depth the text's height "
                    "above the surface (default 1), embed_depth how far it also reaches into the surface (default 0), engrave true to "
                    "sink it by depth for cutting (then make it a negative_volume with edit_part), char_gap the extra space between letters (kerning), line_gap "
                    "between lines, align left/center/right, rotation in degrees about the normal, font (list_fonts) with bold and "
                    "italic. surface: surface (default, wraps onto curved faces), surface_horizontal (on the surface but kept "
                    "level), per_character (each letter on the surface), or flat. Runs in the background; undoable.",
        schema({{"object_id", k_object_id}, {"object_index", k_object_index}, {"object_name", k_object_name},
                {"text", {{"type", "string"}}}, {"position", k_vec3}, {"normal", k_dir},
                {"size", {{"type", "number"}}}, {"depth", {{"type", "number"}}}, {"embed_depth", {{"type", "number"}}},
                {"char_gap", {{"type", "number"}}}, {"line_gap", {{"type", "number"}}},
                {"align", {{"type", "string"}, {"enum", {"left", "center", "right"}}}},
                {"surface", {{"type", "string"}, {"enum", {"surface", "surface_horizontal", "per_character", "flat"}}}},
                {"rotation", {{"type", "number"}}},
                {"font", {{"type", "string"}}}, {"bold", {{"type", "boolean"}}}, {"italic", {{"type", "boolean"}}},
                {"engrave", {{"type", "boolean"}}}},
               {"text", "position"}));
    add("get_filament_params", "Shows a filament preset's settings: by name, or the preset a filament_slot uses (default slot 1). "
                               "Without keys: its G-code and notes, the settings most often tuned, and what it changes from its "
                               "parent preset. keys: exactly these settings. Also says whether it is a user or system preset.",
        schema({{"filament_slot", {{"type", "integer"}, {"minimum", 1}}}, {"name", {{"type", "string"}}},
                {"keys", {{"type", "array"}, {"items", {{"type", "string"}}}}}}));
    add("set_filament_params", "Edits a filament preset (by name, or the one filament_slot uses). params: setting values (numbers, "
                               "enums, true/false; one value for a per-nozzle setting sets all its entries) and G-code/notes text. "
                               "replace: [{key, find, with}] fixes part of a G-code or notes text. action preview (default) saves "
                               "nothing and returns the changes and a confirm_token; show them to the user. If they agree, call "
                               "again with the same changes, the token and action save (overwrites the preset; user presets only, "
                               "never Bambu's system presets). For save_as (a new user preset, then used in filament_slot unless "
                               "use_in_slot is false), give new_name in the preview too: the token covers the name. Refused while the Filament tab has unsaved edits.",
        schema({{"filament_slot", {{"type", "integer"}, {"minimum", 1}}}, {"name", {{"type", "string"}}},
                {"params", {{"type", "object"}}},
                {"replace", {{"type", "array"}, {"items", {{"type", "object"},
                             {"properties", {{"key", {{"type", "string"}}}, {"find", {{"type", "string"}}}, {"with", {{"type", "string"}}}}},
                             {"required", json::array({"key", "find", "with"})}}}}},
                {"action", {{"type", "string"}, {"enum", {"preview", "save", "save_as"}}}},
                {"new_name", {{"type", "string"}}}, {"confirm_token", {{"type", "string"}}},
                {"use_in_slot", {{"type", "boolean"}}}}));
    add("list_fonts", "Lists the fonts installed on this computer, for add_text. query filters by name.",
        schema({{"query", {{"type", "string"}}}}));
}

ToolFn find_tool(const std::string& name)
{
    for (const ToolEntry& e : entries())
        if (name == e.name)
            return e.fn;
    return nullptr;
}

json plate_problems(int plate_index) { return problems_for_plate(plate_index); }

} // namespace MCPTools
} // namespace GUI
} // namespace Slic3r
