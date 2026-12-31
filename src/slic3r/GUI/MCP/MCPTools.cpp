#include "MCPTools.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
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
#include <wx/utils.h>

#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"
#include "libslic3r/Model.hpp"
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
        json       j = {{"index", i}, {"objects", p->get_objects_on_this_plate().size()},
                        {"sliced", p->is_slice_result_valid()}};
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
            (plates().find_instance_belongs(i, k) == idx ? here : elsewhere) = true;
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
        if (p.is_default || !p.is_visible || (!include_incompatible && !p.is_compatible))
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
        if (!p.is_compatible)
            j["compatible"] = false;
        out.push_back(j);
    }
    json res = {{"type", type}, {"presets", out}, {"matched", matched}, {"selected", preset_names(bundle)}};
    if (matched > int(out.size()))
        res["note"] = "Only the first " + std::to_string(out.size()) + " are listed. Narrow it down with query.";
    return res;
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
        bundle.set_filament_preset(idx, name);
        if (!plater()->on_filament_change(idx)) {
            bundle.set_filament_preset(idx, old);
            plater()->on_filament_change(idx);
            return error("Bambu Studio refused the filament for slot " + std::to_string(slot) + "; it is still '" + old + "'.");
        }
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
        res["part"] = {{"index", args["volume_index"]}, {"name", volume->name}, {"type", volume_type(volume->type())}};
    else {
        json parts = json::array();
        for (size_t i = 0; i < obj->volumes.size(); ++i) {
            const ModelVolume* v = obj->volumes[i];
            json p = {{"index", i}, {"name", v->name}, {"type", volume_type(v->type())}};
            if (!v->config.get().keys().empty())
                p["setting_overrides"] = v->config.get().keys().size();
            parts.push_back(p);
        }
        res["parts"] = parts;
    }
    return res;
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
        for (auto it = params_it->begin(); it != params_it->end(); ++it) {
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

    const int ret = p->load_project(wxString::FromUTF8(raw.c_str()));
    if (ret == wxID_CANCEL)
        return error("Bambu Studio did not open the project. See dialogs_answered_no for the reason it gave, if any.");

    json res = {{"opened", raw}, {"plates", plates().get_plate_count()}, {"objects", p->model().objects.size()},
                {"selected", preset_names(*wxGetApp().preset_bundle)}};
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
    if (p->model().objects.empty())
        return error("The project has no objects; there is nothing to save.");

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
    return {{"saved", u8(path)}, {"as_copy", as_copy}};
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
        {"get_object_settings", &tool_get_object_settings},
        {"set_object_settings", &tool_set_object_settings},
        {"open_project", &tool_open_project},
        {"save_project", &tool_save_project},
        {"export_gcode", &tool_export_gcode},
        {"render_plate", &tool_render_plate},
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

    add("list_plates", "Lists the plates: objects on each, whether it has a valid slice, name and lock state, plus the current plate "
                       "and how many objects are on no plate. Shows 'busy' while Bambu Studio is arranging.", none);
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
                               "and the object's parts with their type (part, modifier, negative_volume, support_blocker, support_enforcer).",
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
