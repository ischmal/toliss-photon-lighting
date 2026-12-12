// photoncore install tests — detection, payload resolution, and the install /
// uninstall round trip against a real temp X-Plane tree.
//
// ⚠ THIS FILE REPLACES A CORRECTNESS NET, IT DOES NOT ADD ONE. Until 2026-08-09
// `core/detect.cpp`, `core/actions.cpp` and `core/payload.cpp` had NO C++ tests at
// all: they were covered from Python — `tests/test_actions.py`,
// `test_detect.py`, `test_payload.py`, `test_interior_install.py`,
// `test_screens_install.py` — plus `tests/test_parity.py`, which ran both
// installers over two copies of one fake tree and diffed the results byte for
// byte. Deleting the Python installer deletes all of that at once, so every
// invariant those files pinned had to land here FIRST. The cases below are ports,
// and each keeps the reason it exists: they are shipped bug fixes, not coverage.
//
// What is deliberately NOT here: the `.acf` engine, the marker, the glow token
// swap, the attachment table's renumbering and the RealWings text rewrite. Those
// are unit-testable from a string and live in core_tests.cpp; this file is the
// layer above, where a fake payload meets a fake aircraft folder.
#include "test_harness.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "core/actions.h"
#include "core/backup.h"
#include "core/constants.h"
#include "core/detect.h"
#include "core/fsutil.h"
#include "core/manifest.h"
#include "core/marker.h"
#include "core/acf_attach.h"
#include "core/image_io.h"
#include "core/lit_recolor.h"
#include "core/patch_acf.h"
#include "core/patch_acf_screens.h"
#include "core/patch_integral.h"
#include "core/patch_intensity.h"
#include "core/patch_realwings.h"
#include "core/payload.h"
#include "core/progress.h"
#include "core/version.h"
#include "core/wingmod.h"

namespace fs = std::filesystem;
using namespace photon;

namespace {

// A scratch directory that removes itself, so a failed run never poisons the next.
class TempDir {
public:
    TempDir() {
        const auto base = fs::temp_directory_path();
        for (int i = 0; i < 1000; ++i) {
            fs::path candidate =
                base / ("photon_install_test_" + std::to_string(::rand()) + "_" +
                        std::to_string(i));
            std::error_code ec;
            if (fs::create_directory(candidate, ec) && !ec) {
                path_ = candidate;
                return;
            }
        }
        throw std::runtime_error("could not create a temp directory");
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    const fs::path& path() const { return path_; }
    fs::path operator/(const std::string& name) const { return path_ / name; }

private:
    fs::path path_;
};

void Write(const fs::path& p, const std::string& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    CHECK(fsutil::AtomicWriteBytes(p, data));
}

std::string Read(const fs::path& p) {
    std::string out;
    CHECK(fsutil::ReadFileBytes(p, out));
    return out;
}

bool Exists(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

// Any step line containing `needle` — the steps vector is the installer's own
// account of what it did, and several invariants are only observable there.
bool AnyStep(const std::vector<std::string>& steps, const std::string& needle) {
    for (const std::string& s : steps) {
        if (Contains(s, needle)) return true;
    }
    return false;
}

bool HasEntry(const std::vector<std::string>& v, const std::string& want) {
    return std::find(v.begin(), v.end(), want) != v.end();
}

std::string U8(const fs::path& p) { return fsutil::PathToUtf8(p); }

// ── the fake payload ─────────────────────────────────────────────────────────
// Distinct bytes per arch so a test can assert each `.xpl` lands verbatim rather
// than merely existing. Stand-ins for the compiled binaries: these tests care
// about placement and byte-fidelity, not that the file is a loadable plugin.
const char* kFakeXpl[3][2] = {
    {"win_x64", "MZ  fake win ToLissPhoton.xpl\n"},
    {"mac_x64", "\xcf\xfa\xed\xfe  fake mac ToLissPhoton.xpl\n"},
    {"lin_x64", "\x7f" "ELF  fake lin ToLissPhoton.xpl\n"},
};

// Enough of `realwings_patch.json` to rewrite the two baked lights the fake mod
// OBJ carries. The full-fidelity parse is core_tests.cpp's job; this only has to
// be loadable and produce a patch.
const char* kRwJson = R"({
  "_generated": "GENERATED — DO NOT HAND-EDIT",
  "schema": 1,
  "marker": "# >>> Photon RealWings",
  "sourceAirframe": "a320",
  "classes": {
    "airplane_nav_left_size": { "side": "port", "path": "wing_nav/fence/nav_beam" },
    "airplane_strobe_size":   { "side": null,   "path": "wing_strobe/fence/strobe_beam" }
  },
  "airframes": {
    "a320": {
      "airplane_nav_left_size": {
        "fence": {
          "port":      { "category": "nav", "class": "airplane_nav_bb", "index": 0,
                         "dir": "-0.574 0 -0.819", "offset": null,
                         "branches": [
                           {"hide": "1 1", "rgb": "0.12 0.77 0.25", "intensity": 4000, "cone": "0.2"},
                           {"hide": "0 0", "rgb": "0.06 1 0",       "intensity": 5000, "cone": "0.2"}]},
          "starboard": { "category": "nav", "class": "airplane_nav_bb", "index": 0,
                         "dir": "0.574 0 -0.819", "offset": null,
                         "branches": [
                           {"hide": "1 1", "rgb": "1 0.03 0", "intensity": 4000, "cone": "0.2"},
                           {"hide": "0 0", "rgb": "1 0.1 0",  "intensity": 5000, "cone": "0.2"}]}
        },
        "sharklet": {
          "port":      { "category": "nav", "class": "airplane_nav_bb", "index": 0,
                         "dir": "-0.574 0 -0.819", "offset": null,
                         "branches": [
                           {"hide": "1 1", "rgb": "0.12 0.77 0.25", "intensity": 4000, "cone": "0.2"},
                           {"hide": "0 0", "rgb": "0.06 1 0",       "intensity": 5000, "cone": "0.2"}]},
          "starboard": { "category": "nav", "class": "airplane_nav_bb", "index": 0,
                         "dir": "0.574 0 -0.819", "offset": null,
                         "branches": [
                           {"hide": "1 1", "rgb": "1 0.03 0", "intensity": 4000, "cone": "0.2"},
                           {"hide": "0 0", "rgb": "1 0.1 0",  "intensity": 5000, "cone": "0.2"}]}
        }
      },
      "airplane_strobe_size": {
        "fence": {
          "port":      { "category": "strobe", "class": "airplane_strobe_pm", "index": 0,
                         "dir": "-0.895 -0.094 -0.436", "offset": null,
                         "branches": [
                           {"hide": "1 1", "rgb": "1 1 1", "intensity": 200000, "cone": "0.3"},
                           {"hide": "0 0", "rgb": "1 1 1", "intensity": 250000, "cone": "0.3"}]},
          "starboard": { "category": "strobe", "class": "airplane_strobe_pm", "index": 0,
                         "dir": "0.895 -0.094 -0.436", "offset": null,
                         "branches": [
                           {"hide": "1 1", "rgb": "1 1 1", "intensity": 200000, "cone": "0.3"},
                           {"hide": "0 0", "rgb": "1 1 1", "intensity": 250000, "cone": "0.3"}]}
        },
        "sharklet": {
          "port":      { "category": "strobe", "class": "airplane_strobe_pm", "index": 0,
                         "dir": "-0.895 -0.094 -0.436", "offset": null,
                         "branches": [
                           {"hide": "1 1", "rgb": "1 1 1", "intensity": 200000, "cone": "0.3"},
                           {"hide": "0 0", "rgb": "1 1 1", "intensity": 250000, "cone": "0.3"}]},
          "starboard": { "category": "strobe", "class": "airplane_strobe_pm", "index": 0,
                         "dir": "0.895 -0.094 -0.436", "offset": null,
                         "branches": [
                           {"hide": "1 1", "rgb": "1 1 1", "intensity": 200000, "cone": "0.3"},
                           {"hide": "0 0", "rgb": "1 1 1", "intensity": 250000, "cone": "0.3"}]}
        }
      }
    }
  }
})";

// A complete `payload/` — every axis the installer can resolve, with stub
// contents. Built once per test into its own temp dir and pointed at with
// `payload::SetPayloadDir`, which is exactly what the Python suite did by
// reassigning `payload.PAYLOAD_DIR`.
//
// ⚠ EVERY interior texture must be present. `InteriorTextureFiles()` treats a
// missing one as an error rather than a skip — shipping 9 of 11 leaves the
// cockpit half-retextured, which reads in-sim as a broken mod.
class FakePayload {
public:
    explicit FakePayload(const fs::path& root) : root_(root) {
        for (const Airframe& af : Airframes()) {
            for (const std::string& wing : WingsFor(af.key)) {
                Write(root_ / "objs" / wing / af.objName,
                      std::string("I\n800\nOBJ\n\nPOINT_COUNTS\t0\t0\t0\t0\n"
                                  "# payload obj ") + af.key + " " + wing + "\n");
            }
        }
        // One real light line rides in the stub so the intensity re-apply has
        // a slot 8 to scale — the numbers are the dome lamp's from the real
        // generated file.
        Write(root_ / "objs" / "interior" / kInteriorObj,
              "I\n800\nOBJ\n\nPOINT_COUNTS\t0\t0\t0\t0\n"
              "# ToLissPhoton/interior/dome\n"
              "\tLIGHT_PARAM\tairplane_panel_sp -0.472 1.09 -3.35 1 0.37 0.16 "
              "0 1.414 0 0 0 1\n");
        // ⚠ PER AIRFRAME, and the stub says WHICH — the whole hazard this layout
        // exists to remove is installing one airframe's six positions into
        // another, where every light draws and every light is in the wrong place.
        // A stub that read the same for all of them could not catch that.
        for (const std::string& key : ScreensAirframes()) {
            Write(root_ / "objs" / "screens" / key / kScreensObj,
                  "I\n800\nOBJ\n\nPOINT_COUNTS\t0\t0\t0\t0\n# screens " + key + "\n");
        }
        for (const std::string& t : InteriorTextures()) {
            Write(root_ / "textures" / "interior" / t, "PNG stub " + t);
        }
        for (const auto& row : kFakeXpl) {
            Write(root_ / "plugin" / kPluginFolder / row[0] / kXplName, row[1]);
        }
        Write(root_ / kPluginDataDirName / kPanelFxFile, "# panel fx stub\n");
        Write(root_ / kPluginDataDirName / "overlays" / "fcu.png", "PNG overlay fcu");
        Write(root_ / kPluginDataDirName / "overlays" / "pfd.png", "PNG overlay pfd");
        Write(root_ / patch_realwings::kPatchJson, kRwJson);
        payload::SetPayloadDir(U8(root_));
    }

    const fs::path& path() const { return root_; }

private:
    fs::path root_;
};

// ── the fake aircraft ────────────────────────────────────────────────────────
// A minimal `<X-Plane>/Aircraft/<folder>/objects/` holding an original,
// non-Photon exterior OBJ, as if freshly installed from ToLiss.
class FakeAircraft {
public:
    FakeAircraft(const fs::path& tmp, const std::string& airframe = "a320",
                 const std::string& folder = "ToLissA320_V1p3p2") {
        airframe_ = airframe;
        const Airframe* af = AirframeByKey(airframe);
        CHECK(af != nullptr);
        root_ = tmp / "X-Plane 12";
        folder_ = root_ / "Aircraft" / folder;
        objects_ = folder_ / "objects";
        objPath_ = objects_ / af->objName;
        Write(objPath_, kOriginalObj);
        std::error_code ec;
        fs::create_directories(root_ / "Resources" / "plugins", ec);
    }

    static constexpr const char* kOriginalObj =
        "I\n800\nOBJ\n\nGLOBAL_cockpit_lit\nPOINT_COUNTS\t0\t0\t0\t0\n"
        "# ORIGINAL STOCK CONTENT\n";

    actions::Options Opts(const std::string& wing = "stock") const {
        actions::Options o;
        o.airframeKey = airframe_;
        o.aircraftPath = U8(folder_);
        o.wing = wing;
        o.xplaneRoot = U8(root_);
        return o;
    }

    const fs::path& root() const { return root_; }
    const fs::path& folder() const { return folder_; }
    const fs::path& objects() const { return objects_; }
    const fs::path& objPath() const { return objPath_; }
    // ⚠ BESIDE objects/, NOT INSIDE IT. The old location has its own accessor
    // because several cases below have to BUILD one to migrate.
    fs::path backupDir() const { return folder_ / kBackupDirName; }
    fs::path legacyBackupDir() const { return objects_ / kBackupDirName; }
    fs::path pluginRoot() const {
        return root_ / "Resources" / "plugins" / kPluginFolder;
    }

private:
    std::string airframe_;
    fs::path root_, folder_, objects_, objPath_;
};


// -- the progress recorder ---------------------------------------------------
// Everything `ProgressFn` reported during a run, in order.
//
// WARNING: this exists because the old bar failed SILENTLY. `ProgressFn` was called
// from exactly one loop - the interior texture copy - so an install without the
// cockpit mod reported NOTHING and the bar sat at 0% until the run ended and the GUI
// set it to 1.0 itself. Nothing in the code read as wrong; the callback was simply
// never reached, and a bar that goes 0 -> 100 looks like a fast install.
struct ProgressLog {
    std::vector<double> fractions;
    std::vector<std::string> steps;

    static void Callback(double f, const std::string& step, void* self) {
        auto* p = static_cast<ProgressLog*>(self);
        p->fractions.push_back(f);
        p->steps.push_back(step);
    }
    void AttachTo(actions::Options& o) {
        o.progress = &Callback;
        o.progressUserData = this;
    }
    bool SawStep(const std::string& name) const {
        return std::find(steps.begin(), steps.end(), name) != steps.end();
    }
    double Last() const { return fractions.empty() ? -1.0 : fractions.back(); }
};

// A SkunkCrafts cfg, the pipe-delimited form the real files use.
std::string SkunkCfg(const std::string& module, const std::string& name,
                     const std::string& version) {
    return "module|" + module + "\nname|" + name + "\nversion|" + version + "\n";
}

// A STOCK `.acf`: the cockpit spot block as ToLiss ships it, plus an `_obja` table
// with a `lights_inn.obj` frame for the screens attachment to copy a row from.
//
// ⚠ THE SPOT NAMES ARE THE SENTINEL AND IT READS BACKWARDS. A stock file names a
// DATAREF per spot; the install rewrites the three to the literal `none`, which is
// ToLiss's own idiom for "no spot here" (the A339 ships one). So `none` means
// PATCHED, and a fixture written with `none` is already-installed — it makes the
// install a no-op the test still passes, and it makes the reversal look wrong when
// it is right. Cost an hour on 2026-08-09.
//
// ⚠ THE SECOND LINE IS A REAL FORMAT STAMP. `1200 Version` is how X-Plane marks an
// XP12 `.acf` and `1100 Version` an XP11 one, and `acf::IsForXp12` reads it to
// decide which variants Photon writes to — so a fixture for the XP11 pair asks for
// 1100 here rather than being spelled `_XP11` in its filename.
std::string StockAcf(int formatVersion = 1200) {
    return std::string("I\r\n") + std::to_string(formatVersion) + " Version\r\n" +
        "ACF\r\n"
        "P acf/_spot1_3d_xyz/1 1.000000000\r\n"
        "P acf/_spot_angle/0 0.000000000\r\n"
        "P acf/_spot_size/0 20.000000000\r\n"
        "P acf/_spot_size/1 28.010000229\r\n"
        "P acf/_spot_size/2 38.009998322\r\n"
        "P acf/_spot_the/0 -70.000000000\r\n"
        "P acf/_spot_psi/0 -20.000000000\r\n"
        "P acf/_spot_name_3d/0 sim/cockpit2/electrical/panel_brightness_ratio[0]\r\n"
        "P acf/_spot_name_3d/1 sim/cockpit2/electrical/panel_brightness_ratio[3]\r\n"
        "P acf/_spot_name_3d/2 ckpt/lights/map\r\n"
        "P acf/_spot_name_3d/3 none\r\n"
        "P _obja/0/_v10_att_file_stl fuselage.obj\r\n"
        "P _obja/0/_v10_att_y_acf_prt_ref 0.000000000\r\n"
        "P _obja/1/_v10_att_file_stl lights_inn.obj\r\n"
        "P _obja/1/_v10_att_y_acf_prt_ref 0.000000000\r\n"
        "P _obja/count 2\r\n";
}

// ─── integral-lighting fixtures ──────────────────────────────────────────────
// ⚠ A REAL PNG, IN TOLISS'S OWN STOCK PLACARD AMBER. Both halves matter: the
// install decodes these for real, and rgb(255,150,89) is the exact color both
// `LooksRecolored` and the fitted curve are calibrated against — a stub of
// arbitrary pixels would make the "is this already ours?" test answer by
// accident rather than for the stated reason.
void WriteFlatLit(const fs::path& p, int side, unsigned char r, unsigned char g,
                  unsigned char b) {
    lit::Image img;
    img.width = side;
    img.height = side;
    img.pixels.assign(static_cast<std::size_t>(side) * side * 4, 0);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        img.pixels[i] = r;
        img.pixels[i + 1] = g;
        img.pixels[i + 2] = b;
        img.pixels[i + 3] = 255;
    }
    std::string err;
    CHECK(image::SavePng(p, img, err));
}

void WriteStockLit(const fs::path& p, int side) {
    WriteFlatLit(p, side, 255, 150, 89);
}

// The same atlas AFTER our incandescent recolor — rgb(255,124,0), the shipped
// placard output. Blue at zero against red at full is what `LooksRecolored`
// keys on, so this is "provably ours" for the same stated reason WriteStockLit
// is provably stock.
void WriteRecoloredLit(const fs::path& p, int side) {
    WriteFlatLit(p, side, 255, 124, 0);
}

// An OBJ8 shaped like `lamps.obj`: header, vertex/index tables, then drawing.
std::string BindingObj(const std::string& day, const std::string& lit) {
    return "I\r\n800\r\nOBJ\r\n\r\nGLOBAL_cockpit_lit\r\nTEXTURE\t" + day +
           "\r\nTEXTURE_LIT\t" + lit +
           "\r\nPOINT_COUNTS\t3\t0\t0\t3\r\n"
           "VT\t0 0 0\t0 1 0\t0 0\r\n"
           "VT\t1 0 0\t0 1 0\t1 0\r\n"
           "VT\t0 1 0\t0 1 0\t0 1\r\n"
           "IDX10\t0 1 2 0 1 2 0 1 2 0\r\n"
           "ATTR_light_level\t0\t1\tckpt/brt/pedistal\t1500\r\n"
           "TRIS\t0\t3\r\n";
}

// StockAcf plus the rows that make `lamps.obj` and `knobs.obj` DRAWN.
//
// ⚠ SHAPED LIKE THE REAL TABLE, and the shape is what several of these tests are
// about. On a real A320 the flight-deck objects sit together near the top
// (knobs 10, lights_inn 11, lamps 12) and the TRANSPARENT ones are last
// (windows 35, GlassInterior 44) — X-Plane walks `_obja` in index order, so that
// tail is where the aircraft's own alpha sorting is decided. A fixture with no
// glass after the cockpit could not fail when a twin is appended to the end,
// which is exactly the bug that shipped on 2026-08-24.
//
// ⚠ Each row carries its own distinct datum, so a twin attached with the wrong
// frame is visible rather than merely plausible.
std::string IntegralAcf() {
    return std::string(
        "I\r\n1200 Version\r\nACF\r\n"
        "P acf/_spot_name_3d/0 sim/cockpit2/electrical/panel_brightness_ratio[0]\r\n"
        "P acf/_spot_name_3d/1 sim/cockpit2/electrical/panel_brightness_ratio[3]\r\n"
        "P acf/_spot_name_3d/2 ckpt/lights/map\r\n"
        "P acf/_spot_name_3d/3 none\r\n"
        "P _obja/0/_v10_att_file_stl fuselage.obj\r\n"
        "P _obja/0/_v10_att_y_acf_prt_ref 0.000000000\r\n"
        "P _obja/1/_v10_att_file_stl knobs.obj\r\n"
        "P _obja/1/_v10_att_y_acf_prt_ref 31.500000000\r\n"
        "P _obja/2/_v10_att_file_stl lights_inn.obj\r\n"
        "P _obja/2/_v10_att_y_acf_prt_ref 0.000000000\r\n"
        "P _obja/3/_v10_att_file_stl lamps.obj\r\n"
        "P _obja/3/_v10_att_y_acf_prt_ref 20.750000000\r\n"
        "P _obja/4/_v10_att_file_stl GlassInterior.obj\r\n"
        "P _obja/4/_v10_att_y_acf_prt_ref 0.000000000\r\n"
        "P _obja/count 5\r\n");
}

// A cockpit whose placard and knob atlases are real, stock, and drawn.
void GiveIntegralCockpit(const FakeAircraft& fa) {
    Write(fa.folder() / "ToLissA320.acf", IntegralAcf());
    Write(fa.objects() / "lamps.obj", BindingObj("text.png", "text_LIT.png"));
    Write(fa.objects() / "knobs.obj", BindingObj("knobs.png", "knobs_LIT.png"));
    WriteStockLit(fa.objects() / "text_LIT.png", 512);
    WriteStockLit(fa.objects() / "text.png", 512);
    WriteStockLit(fa.objects() / "knobs_LIT.png", 512);
}

actions::NullLog gLog;

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// detect — identification is by CONTENT, never by folder name or location
// ─────────────────────────────────────────────────────────────────────────────
TEST("detect: a root needs both Aircraft/ and Resources/") {
    TempDir tmp;
    CHECK(!detect::IsValidRoot(U8(tmp / "nope")));
    std::error_code ec;
    fs::create_directories(tmp.path() / "half" / "Aircraft", ec);
    CHECK(!detect::IsValidRoot(U8(tmp / "half")));
    fs::create_directories(tmp.path() / "whole" / "Aircraft", ec);
    fs::create_directories(tmp.path() / "whole" / "Resources", ec);
    CHECK(detect::IsValidRoot(U8(tmp / "whole")));
}

TEST("detect: the SkunkCrafts cfg is pipe-delimited and drops a leading v") {
    const detect::SkunkCfg cfg = detect::ParseSkunkCfg(
        "module|https://…/aircraft-repositories/A321/\nname|ToLiss A321\n"
        "version|v1.4.1\nnoise|ignored\n");
    CHECK_EQ(cfg.module, std::string("https://…/aircraft-repositories/A321/"));
    CHECK_EQ(cfg.name, std::string("ToLiss A321"));
    CHECK_EQ(cfg.version, std::string("1.4.1"));
}

TEST("detect: a missing cfg is empty, never an error") {
    TempDir tmp;
    const detect::SkunkCfg cfg = detect::ReadSkunkCfg(U8(tmp.path()));
    CHECK(cfg.module.empty());
    CHECK(cfg.name.empty());
}

TEST("detect: the cfg MODULE identifies an aircraft in a renamed folder") {
    // ⚠ The whole point of content-based detection: users rename the folder and
    // drop installs in sub-hangars. A folder called "My A321" with no recognizable
    // name must still be found.
    TempDir tmp;
    const fs::path dir = tmp / "My Favourite Bus";
    Write(dir / "skunkcrafts_updater.cfg",
          SkunkCfg("https://x/aircraft-repositories/A321/", "Something Else", "1.4.1"));
    CHECK_EQ(detect::IdentifyAirframe(U8(dir)), std::string("a321"));
}

TEST("detect: the cfg NAME identifies when the module URL is unrecognized") {
    TempDir tmp;
    const fs::path dir = tmp / "renamed";
    Write(dir / "skunkcrafts_updater.cfg",
          SkunkCfg("https://x/some-other-repo/", "ToLiss A330-900", "1.0.4"));
    CHECK_EQ(detect::IdentifyAirframe(U8(dir)), std::string("a339"));
}

TEST("detect: with no usable cfg the OBJ FILENAME is the fingerprint") {
    // ⚠ And this is why kInteriorObj must never sit in the Airframe::objName slot:
    // lights_inn.obj is byte-identical across A319/A320/A321, so it would make
    // every A3xx match every other one.
    TempDir tmp;
    const fs::path dir = tmp / "no-cfg-at-all";
    Write(dir / "objects" / "lights_out319_XP12.obj", "I\n800\nOBJ\n");
    CHECK_EQ(detect::IdentifyAirframe(U8(dir)), std::string("a319"));
}

TEST("detect: a folder that is none of ours identifies as nothing") {
    TempDir tmp;
    const fs::path dir = tmp / "Cessna 172";
    Write(dir / "objects" / "wing.obj", "I\n800\nOBJ\n");
    CHECK(detect::IdentifyAirframe(U8(dir)).empty());
}

TEST("detect: the a339 fingerprint needs the .acf's ICAO — an A340 is nobody") {
    // ⚠ ExternalLights_XP12.obj is ToLiss's name for EVERY newer airframe's
    // exterior lights OBJ — the A340 carries it too, and presence alone put an
    // A340 on the installer's aircraft list as an installable A330-900 (field
    // report, 2026-08-16). Its cfg does not save it: the module URL and the
    // display name match no row, so the walk falls through to the fingerprint.
    TempDir tmp;
    const fs::path dir = tmp / "ToLissA340_V1p0p0";
    Write(dir / "skunkcrafts_updater.cfg",
          SkunkCfg("https://x/aircraft-repositories/A340-600/",
                   "ToLiss A340-600", "1.0.0"));
    Write(dir / "objects" / "ExternalLights_XP12.obj", "I\n800\nOBJ\n");
    Write(dir / "A340-600.acf",
          "I\r\n1200 Version\r\nACF\r\nPROPERTIES_BEGIN\r\n"
          "P acf/_ICAO A346\r\nPROPERTIES_END\r\n");
    CHECK(detect::IdentifyAirframe(U8(dir)).empty());
}

TEST("detect: the same fingerprint WITH the A330-900's stamp is the a339") {
    // The corroborating half of the test above: a renamed A339 folder with no
    // usable cfg still identifies, because its own .acf says who it is.
    TempDir tmp;
    const fs::path dir = tmp / "My Widebody";
    Write(dir / "objects" / "ExternalLights_XP12.obj", "I\n800\nOBJ\n");
    Write(dir / "A330-900.acf",
          "I\r\n1200 Version\r\nACF\r\nPROPERTIES_BEGIN\r\n"
          "P acf/_ICAO A339\r\nPROPERTIES_END\r\n");
    CHECK_EQ(detect::IdentifyAirframe(U8(dir)), std::string("a339"));
    // ⚠ and a leftover `.acf.bak` with the WRONG stamp must not poison it —
    // both wing mods leave such copies behind forever.
    Write(dir / "A330-900.acf.bak",
          "I\r\n1200 Version\r\nACF\r\nPROPERTIES_BEGIN\r\n"
          "P acf/_ICAO A346\r\nPROPERTIES_END\r\n");
    CHECK_EQ(detect::IdentifyAirframe(U8(dir)), std::string("a339"));
}

TEST("detect: an a339 whose .acf cannot corroborate falls to the folder glob") {
    // ⚠ The corroboration must fail OPEN for the real aircraft: a damaged A339
    // install with no readable .acf still identifies by step 4's folder-name
    // glob rather than vanishing from the list.
    TempDir tmp;
    const fs::path dir = tmp / "ToLissA339_V1p0p4";
    Write(dir / "objects" / "ExternalLights_XP12.obj", "I\n800\nOBJ\n");
    CHECK_EQ(detect::IdentifyAirframe(U8(dir)), std::string("a339"));
}

TEST("detect: an A340 does not appear in the aircraft list at all") {
    // The user-visible half: DetectAircraft drops what IdentifyAirframe cannot
    // name, and all three front-ends render that list verbatim — so this IS
    // the "not shown as supported" contract.
    TempDir tmp;
    const fs::path root = tmp / "X-Plane 12";
    std::error_code ec;
    fs::create_directories(root / "Resources" / "plugins", ec);
    const fs::path dir = root / "Aircraft" / "ToLissA340_V1p0p0";
    Write(dir / "objects" / "ExternalLights_XP12.obj", "I\n800\nOBJ\n");
    Write(dir / "A340-600.acf",
          "I\r\n1200 Version\r\nACF\r\nPROPERTIES_BEGIN\r\n"
          "P acf/_ICAO A346\r\nPROPERTIES_END\r\n");
    CHECK(detect::DetectAircraft(U8(root)).empty());
}

TEST("detect: a fresh aircraft reads as not installed") {
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    const detect::Status st = detect::PhotonStatus(U8(fa.objects()));
    CHECK(!st.installed);
    CHECK(st.version.empty());
}

TEST("detect: with no manifest the OBJ MARKER still reports the install") {
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.objPath(),
          std::string("I\n800\nOBJ\n\nPOINT_COUNTS\t0\t0\t0\t0\n") +
              kMarkerPrefix + "0.7 wing: durantula\n");
    const detect::Status st = detect::PhotonStatus(U8(fa.objects()));
    CHECK(st.installed);
    CHECK_EQ(st.version, std::string("0.7"));
    CHECK_EQ(st.wing, std::string("durantula"));
}

TEST("detect: the manifest outranks the marker for version and wing") {
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.objPath(),
          std::string("I\n800\nOBJ\n\nPOINT_COUNTS\t0\t0\t0\t0\n") +
              kMarkerPrefix + "0.6 wing: stock\n");
    manifest::Manifest m;
    m.present = true;
    m.version = "0.8";
    m.wing = "realwings";
    std::string err;
    CHECK(manifest::Write(U8(fa.objects()), m, err));

    const detect::Status st = detect::PhotonStatus(U8(fa.objects()));
    CHECK(st.installed);
    CHECK_EQ(st.version, std::string("0.8"));
    CHECK_EQ(st.wing, std::string("realwings"));
    CHECK(!st.stale);
}

TEST("detect: manifest present but marker GONE is STALE, not installed-and-fine") {
    // ⚠ THE MARKER CORROBORATES THE MANIFEST. An aircraft update replaces the OBJ
    // and takes our edit with it while leaving the bookkeeping behind; without this
    // the installer reports a healthy install over a reverted file.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    manifest::Manifest m;
    m.present = true;
    m.version = kPhotonVersion;
    m.wing = "stock";
    std::string err;
    CHECK(manifest::Write(U8(fa.objects()), m, err));
    // fa.objPath() is still the pristine ToLiss file — no marker in it.
    const detect::Status st = detect::PhotonStatus(U8(fa.objects()));
    CHECK(st.installed);
    CHECK(st.stale);
}

TEST("detect: the interior is a SECOND, INDEPENDENT status axis") {
    // ⚠ Deliberately not folded into PhotonStatus, which scans only the exterior
    // OBJs: an aircraft with the interior installed and the exterior reverted would
    // otherwise read as "not installed at all" and hide a live modification.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.objects() / kInteriorObj,
          std::string("I\n800\nOBJ\n\nPOINT_COUNTS\t0\t0\t0\t0\n") + kMarkerPrefix +
              "0.8 wing: stock\nANIM_hide 0.5 2.5 " + kInteriorObjNeedle + "dome\n");
    CHECK(detect::InteriorStatus(U8(fa.objects())).installed);
    CHECK(!detect::PhotonStatus(U8(fa.objects())).installed);
}

TEST("detect: aircraft are found in SUB-HANGARS, not just directly under Aircraft/") {
    TempDir tmp;
    const fs::path root = tmp / "X-Plane 12";
    std::error_code ec;
    fs::create_directories(root / "Resources", ec);
    const fs::path nested = root / "Aircraft" / "My Hangar" / "Buses" / "renamed-a320";
    Write(nested / "skunkcrafts_updater.cfg",
          SkunkCfg("https://x/aircraft-repositories/A320/", "ToLiss A320", "1.3.2"));
    Write(nested / "objects" / "lights_out320_XP12.obj", "I\n800\nOBJ\n");

    const std::vector<detect::Aircraft> found = detect::DetectAircraft(U8(root));
    CHECK_EQ(found.size(), std::size_t(1));
    CHECK_EQ(found[0].airframe, std::string("a320"));
    CHECK_EQ(found[0].acVer, std::string("1.3.2"));
    // The label keeps the path relative to Aircraft/, so two same-named folders in
    // different hangars are still tellable apart in the list.
    CHECK(Contains(found[0].folder, "My Hangar"));
}

TEST("detect: the last-airframe check compares PATHS, not folder names") {
    // Nested layouts can hold same-named folders in different hangars; comparing on
    // the name would keep the shared plugin installed for an aircraft that is gone.
    TempDir tmp;
    const fs::path root = tmp / "X-Plane 12";
    std::error_code ec;
    fs::create_directories(root / "Resources", ec);
    const fs::path a = root / "Aircraft" / "HangarA" / "ToLissA320";
    const fs::path b = root / "Aircraft" / "HangarB" / "ToLissA320";
    for (const fs::path& p : {a, b}) {
        Write(p / "skunkcrafts_updater.cfg",
              SkunkCfg("https://x/aircraft-repositories/A320/", "ToLiss A320", "1.3.2"));
        Write(p / "objects" / "lights_out320_XP12.obj",
              std::string("I\n800\nOBJ\n\nPOINT_COUNTS\t0\t0\t0\t0\n") +
                  kMarkerPrefix + "0.8 wing: stock\n");
    }
    CHECK(detect::AnyOtherAirframeHasPhoton(U8(root), U8(a)));
    // Remove B's marker and A is the only one left carrying Photon.
    Write(b / "objects" / "lights_out320_XP12.obj", "I\n800\nOBJ\n");
    CHECK(!detect::AnyOtherAirframeHasPhoton(U8(root), U8(a)));
}

// ─────────────────────────────────────────────────────────────────────────────
// payload
// ─────────────────────────────────────────────────────────────────────────────
TEST("payload: `payload/` wins over `data/` beside the binary") {
    // ⚠ TWO NAMES, ONE BINARY: a checkout stages `payload/`, a shipped bundle ships
    // `data/`. The order matters — a repo checkout that has staged a payload must
    // never be shadowed by a stale `data/` left over from a bundle build.
    TempDir tmp;
    const fs::path dir = tmp / "beside";
    Write(dir / "payload" / "objs" / "stock" / "lights_out320_XP12.obj", "from payload");
    Write(dir / "data" / "objs" / "stock" / "lights_out320_XP12.obj", "from data");
    payload::InitFromExecutable(U8(dir / "photon-installer"));
    CHECK_EQ(payload::ObjText("stock", "a320"), std::string("from payload"));

    // With only `data/` present, that is what a download reads.
    std::error_code ec;
    fs::remove_all(dir / "payload", ec);
    payload::InitFromExecutable(U8(dir / "photon-installer"));
    CHECK(payload::Available());
    CHECK_EQ(payload::ObjText("stock", "a320"), std::string("from data"));
}

TEST("payload: the WING GATE fires before the bundle check") {
    // ⚠ Otherwise `a339 + durantula` reports "this build is incomplete" and sends
    // the user to re-download over a combination that does not exist and never will.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    CHECK_THROWS(payload::ObjText("durantula", "a339"), payload::PayloadError);
    // …and the supported combination still resolves out of the same bundle.
    CHECK(Contains(payload::ObjText("stock", "a339"), "payload obj a339 stock"));
}

TEST("payload: an EMPTY bundle dir still fails per-artifact, not up front") {
    // ⚠ `Available()` answers "is there a payload folder", NOT "is it complete".
    // Completeness is decided per artifact, at the point of use, so a bundle
    // missing only the interior can still do an exterior install rather than
    // refusing wholesale.
    TempDir tmp;
    const fs::path dir = tmp / "empty";
    std::error_code ec;
    fs::create_directories(dir / "payload", ec);
    payload::InitFromExecutable(U8(dir / "photon-installer"));
    CHECK(payload::Available());
    CHECK(!payload::InteriorAvailable());
    // ⚠ Per airframe since the a339 joined: its OBJ is a different file, so one
    // bool cannot answer for the fleet. Both are asked here because "missing"
    // must be per artifact — a bundle short of one airframe's screen-glow OBJ
    // still installs everything else.
    CHECK(!payload::ScreensAvailable("a320"));
    CHECK(!payload::ScreensAvailable("a339"));
    // ⚠ An airframe this feature does not cover reports NOT SUPPORTED rather than
    // "your download is incomplete" — the gate fires before the file check, the
    // same ordering ObjPath uses for wings and for the same reason: never send a
    // user to re-download over a combination that does not exist.
    CHECK_THROWS(payload::ScreensObjPath("a340"), payload::PayloadError);
    CHECK_THROWS(payload::ObjText("stock", "a320"), payload::PayloadError);
}

TEST("payload: the plugin walk skips the user-owned overlays folder") {
    // ⚠ --plugin-dir may legitimately point at a DEPLOYED plugin folder, which on a
    // dev machine holds that dev's own overlay images. A blind walk carries them
    // into every install.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    Write(pay.path() / "plugin" / kPluginFolder / "overlays" / "mine.png", "dev image");
    for (const auto& f : payload::PluginFiles()) {
        CHECK(!Contains(f.first, "overlays/"));
    }
}

TEST("payload: every interior texture must be present, a missing one is an error") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    CHECK(payload::InteriorAvailable());
    CHECK_EQ(payload::InteriorTextureFiles().size(), InteriorTextures().size());
    std::error_code ec;
    fs::remove(pay.path() / "textures" / "interior" / "knobs.png", ec);
    CHECK(!payload::InteriorAvailable());
}

// ─────────────────────────────────────────────────────────────────────────────
// install / uninstall — the exterior round trip
// ─────────────────────────────────────────────────────────────────────────────
TEST("install: writes the marker and backs up the original") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const std::string original = Read(fa.objPath());

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);
    CHECK(AnyStep(steps, "Backed up"));
    CHECK(AnyStep(steps, "Installed"));

    CHECK(Contains(Read(fa.objPath()),
                   std::string(kMarkerPrefix) + kPhotonVersion + " wing: stock"));
    CHECK_EQ(Read(fa.backupDir() / fa.objPath().filename()), original);
}

TEST("install: the manifest records version, wing and the backed-up OBJ") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    CHECK(!manifest::Read(U8(fa.objects())).present);

    actions::Install(fa.Opts("durantula"), gLog);
    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    CHECK(m.present);
    CHECK_EQ(m.version, std::string(kPhotonVersion));
    CHECK_EQ(m.wing, std::string("durantula"));
    CHECK(HasEntry(m.backedUp, U8(fa.objPath().filename())));
}

TEST("install: a reinstall NEVER clobbers the true original backup") {
    // ⚠ _BackupOnce. Overwriting would replace the pristine ToLiss file with a
    // Photon one, and the user's "restore original" would restore our own work.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const std::string original = Read(fa.objPath());

    actions::Install(fa.Opts("stock"), gLog);
    CHECK(Read(fa.objPath()) != original);
    actions::Install(fa.Opts("durantula"), gLog);   // reinstall onto our own file

    CHECK_EQ(Read(fa.backupDir() / fa.objPath().filename()), original);
}

TEST("install: a target with NO stock original is ADDED, so uninstall deletes it") {
    // ⚠ THE THIRD BACKUP OUTCOME. `BackupOnce` has always had it — "nothing to
    // back up (no stock original)" — but it used to return the same false as
    // "already have one", so the file we then wrote landed in NEITHER manifest
    // list: not restorable, not deletable, ours in the user's aircraft forever.
    // Reachable whenever a target is absent — a damaged folder, or a ToLiss
    // update that drops a file we replace.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    std::error_code ec;
    fs::remove(fa.objPath(), ec);            // the stock exterior OBJ is not there

    actions::Install(fa.Opts("stock"), gLog);
    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    const std::string rel = U8(fa.objPath().filename());
    CHECK(HasEntry(m.added, rel));
    CHECK(!HasEntry(m.backedUp, rel));       // never both — restore would resurrect it
    CHECK(Exists(fa.objPath()));

    actions::Uninstall(fa.Opts("stock"), gLog);
    CHECK(!Exists(fa.objPath()));
}

TEST("install: a REINSTALL never enshrines OUR file as the stock original") {
    // ⚠ THE TRAP THE CASE ABOVE OPENS. Second time round the file exists — because
    // we wrote it — so a backup keyed only on "does the target exist" would copy
    // Photon's own OBJ into the backup dir and call it the original, defeating the
    // backup-once rule from the other side. It stays in added[], never in
    // backed_up[], and uninstall still removes it.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    std::error_code ec;
    fs::remove(fa.objPath(), ec);

    actions::Install(fa.Opts("stock"), gLog);
    actions::Install(fa.Opts("durantula"), gLog);

    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    const std::string rel = U8(fa.objPath().filename());
    CHECK(HasEntry(m.added, rel));
    CHECK(!HasEntry(m.backedUp, rel));
    CHECK(!Exists(fa.backupDir() / fa.objPath().filename()));

    actions::Uninstall(fa.Opts("durantula"), gLog);
    CHECK(!Exists(fa.objPath()));
}

TEST("uninstall: restores the original byte for byte and takes the backup dir") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const std::string original = Read(fa.objPath());

    actions::Install(fa.Opts("stock"), gLog);
    actions::Uninstall(fa.Opts("stock"), gLog);

    CHECK_EQ(Read(fa.objPath()), original);
    CHECK(!Exists(fa.backupDir()));
}

// ─────────────────────────────────────────────────────────────────────────────
// the backup folder's location, and the move out of objects/
//
// ⚠ `objects/` IS THE AIRCRAFT'S ASSET FOLDER — what X-Plane resolves OBJ and
// texture references against, and what an aircraft update syncs. Photon kept a
// second, byte-identical copy of ToLiss's own OBJs one level down inside it (on the
// A330-900, hundreds of megabytes of them), which is a thing waiting to be found by
// anything that recurses. It moved to the aircraft root on 2026-08-14.
// ─────────────────────────────────────────────────────────────────────────────

// Put a finished install's bookkeeping back where earlier installers kept it, so
// the next run meets exactly what a real upgrading user has. ⚠ MOVED, NOT COPIED: two folders
// is a state no released version could produce, and testing against it would prove
// nothing about the upgrade this exists for.
void MakeLegacyLayout(const FakeAircraft& fa) {
    std::error_code ec;
    fs::create_directories(fa.legacyBackupDir().parent_path(), ec);
    fs::rename(fa.backupDir(), fa.legacyBackupDir(), ec);
    CHECK(!ec);
    CHECK(!Exists(fa.backupDir()));
}

TEST("backup: the folder lands beside objects/, never inside it") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());

    actions::Install(fa.Opts("stock"), gLog);

    CHECK(Exists(fa.backupDir() / fa.objPath().filename()));
    CHECK(Exists(fa.backupDir() / kManifestName));
    CHECK(!Exists(fa.legacyBackupDir()));
}

TEST("backup: an install MOVES an older layout's folder out of objects/") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const std::string original = Read(fa.objPath());

    actions::Install(fa.Opts("stock"), gLog);
    MakeLegacyLayout(fa);                    // now an older install, exactly

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);

    CHECK(AnyStep(steps, "Moved Photon's backup folder"));
    CHECK(!Exists(fa.legacyBackupDir()));
    // ⚠ THE ORIGINAL, not the copy Photon wrote over it. The move carries the
    // manifest with the files it indexes, so the reinstall reads "already backed
    // up" instead of taking a fresh backup of its own last install.
    CHECK_EQ(Read(fa.backupDir() / fa.objPath().filename()), original);
    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    CHECK(m.present);
    CHECK(HasEntry(m.backedUp, U8(fa.objPath().filename())));
}

TEST("backup: a migrated install still restores the TRUE original on uninstall") {
    // The round trip that matters: the whole point of the move is that nothing a
    // user needs back is lost on the way.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const std::string original = Read(fa.objPath());

    actions::Install(fa.Opts("stock"), gLog);
    MakeLegacyLayout(fa);
    actions::Install(fa.Opts("durantula"), gLog);      // migrates
    actions::Uninstall(fa.Opts("durantula"), gLog);

    CHECK_EQ(Read(fa.objPath()), original);
    CHECK(!Exists(fa.backupDir()));
    CHECK(!Exists(fa.legacyBackupDir()));
}

TEST("backup: an UNMIGRATED install uninstalls from objects/ without moving first") {
    // ⚠ A user may never run another install. Uninstall must therefore work off
    // whichever folder is actually there — and it does NOT migrate on the way,
    // since it is about to delete the folder either way.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const std::string original = Read(fa.objPath());

    actions::Install(fa.Opts("stock"), gLog);
    MakeLegacyLayout(fa);
    actions::Uninstall(fa.Opts("stock"), gLog);

    CHECK_EQ(Read(fa.objPath()), original);
    CHECK(!Exists(fa.legacyBackupDir()));     // and objects/ is left clean
    CHECK(!Exists(fa.backupDir()));
}

TEST("backup: a dry run over a legacy install moves nothing and says so") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Install(fa.Opts("stock"), gLog);
    MakeLegacyLayout(fa);
    const std::string backedUp = Read(fa.legacyBackupDir() / fa.objPath().filename());

    actions::Options o = fa.Opts("stock");
    o.dryRun = true;
    const std::vector<std::string> steps = actions::Install(o, gLog);

    CHECK(AnyStep(steps, "Would move Photon's backup folder"));
    CHECK(Exists(fa.legacyBackupDir()));
    CHECK(!Exists(fa.backupDir()));
    CHECK_EQ(Read(fa.legacyBackupDir() / fa.objPath().filename()), backedUp);
    // ⚠ And it reported against the folder the files are REALLY in — a dry run
    // that describes the post-move world would tell a user their backup is
    // somewhere it is not.
    CHECK(AnyStep(steps, "already backed up"));
}

TEST("backup: the folder carries a README, and uninstall takes it too") {
    // At the aircraft root this folder is somewhere a user browses, so it says what
    // it is — and it must not be what stops the folder being removed on the way out.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());

    actions::Install(fa.Opts("stock"), gLog);
    CHECK(Exists(fa.backupDir() / backup::kReadmeName));
    CHECK(Contains(Read(fa.backupDir() / backup::kReadmeName), "DO NOT DELETE"));

    actions::Uninstall(fa.Opts("stock"), gLog);
    CHECK(!Exists(fa.backupDir()));
}

TEST("uninstall: with nothing installed it refuses rather than half-running") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    CHECK_THROWS(actions::Uninstall(fa.Opts("stock"), gLog), actions::ActionError);
}

TEST("install: a dry run writes absolutely nothing") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const std::string original = Read(fa.objPath());

    actions::Options o = fa.Opts("stock");
    o.dryRun = true;
    actions::Install(o, gLog);

    CHECK_EQ(Read(fa.objPath()), original);
    CHECK(!Exists(fa.backupDir()));
    CHECK(!manifest::Read(U8(fa.objects())).present);
    CHECK(!Exists(fa.pluginRoot()));
}

TEST("install: the plugin lands for EVERY arch, byte for byte") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Install(fa.Opts("stock"), gLog);

    for (const auto& row : kFakeXpl) {
        const fs::path xpl = fa.pluginRoot() / row[0] / kXplName;
        CHECK(Exists(xpl));
        CHECK_EQ(Read(xpl), std::string(row[1]));
    }
}

TEST("install: an unsupported wing fails loudly, never as a mislabeled stock OBJ") {
    // a339 has no wing mods. The UI never offers the combination, but calling in
    // directly must still refuse — otherwise a stock OBJ ships under the durantula
    // label, which is the exact failure make_release's SUPPORTED_WINGS gate exists
    // to prevent on the bundle side.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path(), "a339", "ToLissA339_V1p0p4");
    CHECK_THROWS(actions::Install(fa.Opts("durantula"), gLog), payload::PayloadError);
    // The refusal comes from payload resolution, which runs AFTER the original has
    // been backed up — so a backup folder may exist. What must not exist is a
    // marked OBJ or a manifest claiming the install happened.
    CHECK(!Contains(Read(fa.objPath()), kMarkerPrefix));
    CHECK(!manifest::Read(U8(fa.objects())).present);
}

// ─────────────────────────────────────────────────────────────────────────────
// the plugin: PluginIsCurrent and the identical-file write skip
// ─────────────────────────────────────────────────────────────────────────────
TEST("plugin: PluginIsCurrent is false when absent, true after an install") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    CHECK(!actions::PluginIsCurrent(U8(fa.root())));
    actions::Install(fa.Opts("stock"), gLog);
    CHECK(actions::PluginIsCurrent(U8(fa.root())));
}

TEST("plugin: one differing arch is enough to make it NOT current") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Install(fa.Opts("stock"), gLog);
    Write(fa.pluginRoot() / "win_x64" / kXplName, "# an older build\n");
    CHECK(!actions::PluginIsCurrent(U8(fa.root())));
}

TEST("plugin: a reinstall does NOT rewrite an identical .xpl") {
    // ⚠ X-Plane keeps a loaded `.xpl` memory-mapped and locked, so re-replacing an
    // unchanged one fails with "file in use" on a running sim for zero benefit —
    // and skipping it is exactly what lets an OBJ-only reinstall run with the sim
    // open, which the "please close X-Plane" screen relies on.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Install(fa.Opts("stock"), gLog);

    const fs::path xpl = fa.pluginRoot() / "win_x64" / kXplName;
    const auto before = fs::last_write_time(xpl);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);
    CHECK(AnyStep(steps, "already current"));
    CHECK(fs::last_write_time(xpl) == before);
}

TEST("plugin: a DIFFERING .xpl is rewritten on reinstall") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Install(fa.Opts("stock"), gLog);
    const fs::path xpl = fa.pluginRoot() / "win_x64" / kXplName;
    Write(xpl, "# an older build\n");

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);
    CHECK(AnyStep(steps, "Installed ToLiss Photon plugin"));
    CHECK_EQ(Read(xpl), std::string(kFakeXpl[0][1]));
}

// ─────────────────────────────────────────────────────────────────────────────
// the plugin folder's data files: panelfx.txt + overlays/
// ─────────────────────────────────────────────────────────────────────────────
TEST("plugindata: install writes panelfx.txt and the shipped overlays") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Install(fa.Opts("stock"), gLog);

    CHECK_EQ(Read(fa.pluginRoot() / kPanelFxFile), std::string("# panel fx stub\n"));
    CHECK_EQ(Read(fa.pluginRoot() / "overlays" / "fcu.png"),
             std::string("PNG overlay fcu"));
}

TEST("plugindata: a user's OWN overlay image survives an install and an uninstall") {
    // ⚠ BOTH DIRECTIONS OF THE RULE. Install writes only the names we ship, so a
    // hand-made image survives an upgrade; uninstall removes only those names, so
    // it can never rmtree a folder of PNGs that have no backup and no stock
    // counterpart.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Install(fa.Opts("stock"), gLog);

    const fs::path mine = fa.pluginRoot() / "overlays" / "my_own.png";
    Write(mine, "hand made");
    actions::Install(fa.Opts("stock"), gLog);
    CHECK_EQ(Read(mine), std::string("hand made"));

    actions::Options o = fa.Opts("stock");
    o.removePlugin = true;
    const std::vector<std::string> steps = actions::Uninstall(o, gLog);
    CHECK_EQ(Read(mine), std::string("hand made"));
    CHECK(AnyStep(steps, "Kept your own file"));
}

TEST("plugindata: with no user files the plugin folder goes entirely") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Install(fa.Opts("stock"), gLog);

    actions::Options o = fa.Opts("stock");
    o.removePlugin = true;
    actions::Uninstall(o, gLog);
    CHECK(!Exists(fa.pluginRoot()));
}

// ─────────────────────────────────────────────────────────────────────────────
// RealWings — the one patch that rewrites the USER'S OWN mod files in place
// ─────────────────────────────────────────────────────────────────────────────
namespace {

// A fake RealWings mod folder with two baked wingtip lights, the shape the
// patcher rewrites.
fs::path MakeRealWings(const FakeAircraft& fa) {
    const fs::path modObj = fa.objects() / "RealWings320" / "MainNEO.obj";
    Write(modObj,
          "I\n800\nOBJ\n\n"
          "LIGHT_PARAM airplane_nav_left_size -5.1 0.5 -1.2 1 0 0 4 1000cd 0 0 -1 0.5\n"
          "LIGHT_PARAM airplane_strobe_size -5.2 0.5 -1.3 1 1 1 4 200000cd 0 0 -1 0.5\n");
    return modObj;
}

}  // namespace

TEST("realwings: install patches the mod OBJ and uninstall reverses it") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const fs::path modObj = MakeRealWings(fa);
    const fs::path bak = fs::path(modObj).replace_extension(".obj.bak");

    actions::Install(fa.Opts("realwings"), gLog);
    CHECK(Contains(Read(modObj), patch_realwings::kMarker));
    CHECK(Exists(bak));
    CHECK(manifest::Read(U8(fa.objects())).realwingsPatched);

    actions::Uninstall(fa.Opts("realwings"), gLog);
    CHECK(!Contains(Read(modObj), patch_realwings::kMarker));
    CHECK(!Exists(bak));
}

TEST("realwings: switching to STOCK reverses the in-place mod patch") {
    // ⚠ Regression. Without it the baked wingtip lights double up with the stock
    // OBJ's own, and the patch leaks untracked past a later uninstall.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const fs::path modObj = MakeRealWings(fa);
    const std::string originalMod = Read(modObj);

    actions::Install(fa.Opts("realwings"), gLog);
    CHECK(Contains(Read(modObj), patch_realwings::kMarker));

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);
    CHECK(AnyStep(steps, "Reversed previous RealWings"));
    CHECK_EQ(Read(modObj), originalMod);
    CHECK(!Exists(fs::path(modObj).replace_extension(".obj.bak")));
    CHECK(!manifest::Read(U8(fa.objects())).realwingsPatched);
}

TEST("realwings: a DRY-RUN uninstall leaves the patch and the .bak alone") {
    // ⚠ Regression: the reverse once ignored the dry flag, so a dry-run uninstall
    // really did restore and delete the user's mod backups.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const fs::path modObj = MakeRealWings(fa);

    actions::Install(fa.Opts("realwings"), gLog);
    const std::string patched = Read(modObj);
    const fs::path bak = fs::path(modObj).replace_extension(".obj.bak");
    CHECK(Exists(bak));

    actions::Options o = fa.Opts("realwings");
    o.dryRun = true;
    actions::Uninstall(o, gLog);
    CHECK_EQ(Read(modObj), patched);
    CHECK(Exists(bak));
}

TEST("realwings: a missing mod folder falls back to the base install") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const std::vector<std::string> steps = actions::Install(fa.Opts("realwings"), gLog);
    CHECK(AnyStep(steps, "RealWings mod not found"));
    CHECK(Contains(Read(fa.objPath()), kMarkerPrefix));
}

// ─────────────────────────────────────────────────────────────────────────────
// the skin-glow redirect (a339)
// ─────────────────────────────────────────────────────────────────────────────
namespace {

const char* kMeshObj =
    "I\n800\nOBJ\n\nPOINT_COUNTS 1 0 0 3\n"
    "\tATTR_light_level\t0\t1\tAirbusFBW/ExternalLightBrightnesses[0]\t5000\n"
    "\tATTR_light_level\t0\t1\tAirbusFBW/ExternalLightBrightnesses[12]\t5000\n"
    "\tATTR_light_level\t0\t1\tAirbusFBW/ExternalLightBrightnesses[13]\t5000\n";

}  // namespace

TEST("glow: install redirects only the driven regions and uninstall restores") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path(), "a339", "ToLissA339_V1p0p4");
    const fs::path mesh = fa.objects() / "WingL.obj";
    Write(mesh, kMeshObj);
    const std::string original = Read(mesh);

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);
    CHECK(AnyStep(steps, "skin-glow"));

    const std::string patched = Read(mesh);
    CHECK(Contains(patched, std::string(kGlowNewDataRef) + "[12]"));
    CHECK(Contains(patched, std::string(kGlowNewDataRef) + "[13]"));
    // ⚠ An index Photon does NOT drive must keep reading ToLiss's array — ours
    // would report 0 there and that painted region would simply go dark.
    CHECK(Contains(patched, std::string(kGlowOldDataRef) + "[0]"));
    CHECK(!Contains(patched, std::string(kGlowNewDataRef) + "[0]"));

    CHECK(HasEntry(manifest::Read(U8(fa.objects())).backedUp, "WingL.obj"));
    CHECK_EQ(Read(fa.backupDir() / "WingL.obj"), original);

    actions::Uninstall(fa.Opts("stock"), gLog);
    CHECK_EQ(Read(mesh), original);
}

TEST("glow: a reinstall keeps the TRUE mesh backup") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path(), "a339", "ToLissA339_V1p0p4");
    const fs::path mesh = fa.objects() / "WingL.obj";
    Write(mesh, kMeshObj);
    const std::string original = Read(mesh);

    actions::Install(fa.Opts("stock"), gLog);
    actions::Install(fa.Opts("stock"), gLog);   // over the already-redirected mesh
    CHECK_EQ(Read(fa.backupDir() / "WingL.obj"), original);
}

// ─────────────────────────────────────────────────────────────────────────────
// the interior ("Gus Mod") — the opt-in axis
// ─────────────────────────────────────────────────────────────────────────────
TEST("interior: install writes the OBJ, the textures and the .acf spot patch") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    CHECK(Contains(Read(fa.objects() / kInteriorObj), kInteriorObjNeedle));
    for (const std::string& t : InteriorTextures()) {
        CHECK(Exists(fa.objects() / t));
    }
    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    CHECK(m.interior.installed);
    CHECK(HasEntry(m.interior.acfPatched, "ToLissA320.acf"));

    // ⚠ THE SPOT SENTINEL, BOTH WAYS. The install DISABLES ToLiss's three sim
    // spots by naming them `none` (our OBJ provides its own), and the reversal
    // writes the stock DATAREF NAMES back rather than restoring a snapshot — so it
    // composes with whatever else has edited the file since. Asserting only one
    // direction is what makes the sentinel easy to read backwards.
    const std::string patched = Read(fa.folder() / "ToLissA320.acf");
    CHECK(Contains(patched, "_spot_name_3d/0 none"));
    CHECK(Contains(patched, "_spot_name_3d/1 none"));
    CHECK(Contains(patched, "_spot_name_3d/2 none"));
    CHECK(!Contains(patched, "ckpt/lights/map"));

    actions::Uninstall(o, gLog);
    const std::string reverted = Read(fa.folder() / "ToLissA320.acf");
    CHECK(Contains(reverted,
                   "_spot_name_3d/0 sim/cockpit2/electrical/panel_brightness_ratio[0]"));
    CHECK(Contains(reverted, "_spot_name_3d/2 ckpt/lights/map"));
    // ⚠ Slot 3 was `none` in the stock file and must STAY `none` — the patch owns
    // three spots, not four.
    CHECK(Contains(reverted, "_spot_name_3d/3 none"));
}

TEST("interior: install re-applies the saved cockpit light intensity") {
    // The multiplier lives in the plugin's prefs and in the OBJ's baked
    // values. A reinstall stages a fresh 1x OBJ, so without this re-apply
    // every reinstall silently resets the user's brightness — which reads as
    // the installer having broken the setting.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    Write(fa.root() / "Output" / "preferences" / kProfilesJsonName,
          "{\n  \"$cockpit\": {\"optimized\": 0, \"intensity\": 2.00}\n}\n");

    actions::Options o = fa.Opts();
    o.interior = true;
    actions::Install(o, gLog);

    const std::string obj = Read(fa.objects() / kInteriorObj);
    CHECK(intensity::SameFactor(intensity::FactorIn(obj), 2.0));
    // the stub's dome lamp, slot 8 doubled (1.414 -> 2.828)
    CHECK(Contains(obj, "airplane_panel_sp -0.472 1.09 -3.35 1 0.37 0.16 0 "
                        "2.828 0 0 0 1"));
    // ⚠ both sentinels survive the patch: the cockpit-submenu needle and the
    // installer's own version marker.
    CHECK(Contains(obj, kInteriorObjNeedle));
    CHECK(marker::Parse(obj).found);
}

TEST("interior: no saved intensity stages the payload bytes untouched") {
    // A user who never moved the slider has no "$cockpit"."intensity" entry —
    // and their OBJ must carry no trace of the mechanism at all.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());

    actions::Options o = fa.Opts();
    o.interior = true;
    actions::Install(o, gLog);

    const std::string obj = Read(fa.objects() / kInteriorObj);
    CHECK(!Contains(obj, intensity::kFactorPrefix));
    CHECK(!Contains(obj, intensity::kOrigPrefix));
    CHECK(Contains(obj, "airplane_panel_sp -0.472 1.09 -3.35 1 0.37 0.16 0 "
                        "1.414 0 0 0 1"));
}

TEST("interior: the .acf is CRLF on disk and stays CRLF through both directions") {
    // ⚠ `.acf` files are CRLF, and a text-mode read that universal-newlines them
    // turns a three-line edit into a whole-file rewrite of a file other mods also
    // back up. This exact bug shipped in the Python installer twice (in the OBJ
    // reader and in two patchers) and was only ever caught by a BYTE comparison.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const fs::path acf = fa.folder() / "ToLissA320.acf";
    Write(acf, StockAcf());

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);
    const std::string patched = Read(acf);
    CHECK(!patched.empty());
    CHECK(patched.find("\r\n") != std::string::npos);
    CHECK(patched.find('\n') == patched.find("\r\n") + 1);   // no bare LF first

    actions::Uninstall(o, gLog);
    CHECK_EQ(Read(acf), StockAcf());   // byte-for-byte, terminators included
}

TEST("interior: the two ADDED textures are DELETED on uninstall, never restored") {
    // ⚠ pedals_details_{1,2}.png have no stock counterpart. Restoring a backup that
    // never existed leaves them in the aircraft folder forever.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    for (const std::string& t : InteriorTextures()) {
        if (InteriorTextureIsAdded(t)) {
            CHECK(HasEntry(m.interior.added, t));
            CHECK(!HasEntry(m.backedUp, t));
        }
    }

    actions::Uninstall(o, gLog);
    for (const std::string& t : InteriorTextures()) {
        if (InteriorTextureIsAdded(t)) CHECK(!Exists(fa.objects() / t));
    }
}

TEST("interior: a stock texture we replaced comes back byte for byte") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    const fs::path stockTex = fa.objects() / "chairs_LIT.png";
    Write(stockTex, "THE STOCK TOLISS TEXTURE");

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);
    CHECK(Read(stockTex) != std::string("THE STOCK TOLISS TEXTURE"));

    actions::Uninstall(o, gLog);
    CHECK_EQ(Read(stockTex), std::string("THE STOCK TOLISS TEXTURE"));
}

TEST("interior: a texture with no stock file to replace is DELETED, not orphaned") {
    // The same third outcome on the interior axis, and the likelier way to meet it:
    // seven of the nine textures replace a ToLiss file, so an aircraft missing one
    // (or a future ToLiss that stops shipping it) used to keep our copy forever.
    // ⚠ The two genuinely-added ones must stay a SEPARATE story — they reach
    // interior.added without consulting the disk at all.
    //
    // ⚠ The absent example USED TO BE `knobs_LIT.png` and cannot be any more:
    // that file left the payload on 2026-08-24 and is now DERIVED per aircraft
    // by the integral-lighting step, which reaches `added[]` down a different
    // path. `walls_top_LIT.png` is an ordinary copied texture and asks the
    // question this test means to ask.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    const fs::path present = fa.objects() / "chairs_LIT.png";
    Write(present, "THE STOCK TOLISS TEXTURE");     // this one HAS a stock original
    const fs::path absent = fa.objects() / "walls_top_LIT.png";   // this one does not

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    CHECK(HasEntry(m.backedUp, "chairs_LIT.png"));
    CHECK(!HasEntry(m.interior.added, "chairs_LIT.png"));
    CHECK(HasEntry(m.interior.added, "walls_top_LIT.png"));
    CHECK(!HasEntry(m.backedUp, "walls_top_LIT.png"));

    actions::Uninstall(o, gLog);
    CHECK_EQ(Read(present), std::string("THE STOCK TOLISS TEXTURE"));   // restored
    CHECK(!Exists(absent));                                            // deleted
}

TEST("interior: a livery .dds that SHADOWS our texture is moved aside and put back") {
    // ⚠ X-Plane substitutes a `.dds` for the `.png` an OBJ names, so a livery
    // shipping chairs_LIT.dds wins over ours and the whole mod is invisible in that
    // livery. The fix is to back the livery file up and REMOVE it.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    const fs::path liveryTex =
        fa.folder() / "liveries" / "Some Airline" / "objects" / "chairs_LIT.dds";
    Write(liveryTex, "LIVERY OVERRIDE");

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);
    CHECK(!Exists(liveryTex));
    CHECK(!manifest::Read(U8(fa.objects())).interior.liveriesPatched.empty());

    actions::Uninstall(o, gLog);
    CHECK_EQ(Read(liveryTex), std::string("LIVERY OVERRIDE"));
}

// The UTF-8 bytes of names a painter would actually use — spelled as escapes so the
// source file's own encoding can never be what the test is testing.
//   "Aer Lingus – EI-DEP (é ü °)"   every character inside Windows-1252
//   "Türk Hava Yolları TC-JPU"      ı is NOT in Windows-1252
//   "Аэрофлот"                       Cyrillic: nothing in it is
const char* const kLiveryCp1252   = "Aer Lingus \xE2\x80\x93 EI-DEP (\xC3\xA9 \xC3\xBC \xC2\xB0)";
const char* const kLiveryTurkish  = "T\xC3\xBCrk Hava Yollar\xC4\xB1 TC-JPU";
const char* const kLiveryCyrillic = "\xD0\x90\xD1\x8D\xD1\x80\xD0\xBE\xD1\x84\xD0\xBB\xD0\xBE\xD1\x82";

// actions.cpp's LiveryBackupName, restated: the aircraft-relative POSIX path with
// every `/` flattened to `__`. It is private there; spelling it out here means a
// change to the scheme shows up as a failing look-up rather than a silent one.
std::string FlatBackupName(const std::string& relPosix) {
    std::string out;
    for (char c : relPosix) {
        if (c == '/') out += "__";
        else out.push_back(c);
    }
    return out;
}

TEST("interior: livery names outside ASCII survive the round trip (Windows-1252 and beyond)") {
    // ⚠ SHIPPED BUG, 2026-08-22. The livery scan built the manifest entry with
    // path::generic_string(), which on MSVC narrows through the ANSI code page: an
    // en dash or an é came back as CP1252 bytes the JSON writer REJECTED (the
    // install failed at its LAST step, with no manifest and the livery's texture
    // already removed), and a character the page cannot spell at all — Turkish ı,
    // Cyrillic — THREW out of the loop half-way through. Three liveries, the three
    // shapes that failed; every one must be backed up under its real name, recorded
    // in UTF-8, and put back.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    const char* const names[] = {kLiveryCp1252, kLiveryTurkish, kLiveryCyrillic};
    std::vector<fs::path> textures;
    for (const char* name : names) {
        const fs::path tex = fa.folder() / "liveries" / fsutil::PathFromUtf8(name) /
                             "objects" / "chairs_LIT.dds";
        Write(tex, std::string("LIVERY OVERRIDE ") + name);
        textures.push_back(tex);
    }

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);   // used to throw out of the livery loop

    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    CHECK(m.present);
    CHECK_EQ(m.interior.liveriesPatched.size(), std::size_t(3));
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(!Exists(textures[i]));
        // Recorded as UTF-8, POSIX-separated — the spelling PathFromUtf8 reverses.
        const std::string rel =
            std::string("liveries/") + names[i] + "/objects/chairs_LIT.dds";
        CHECK(HasEntry(m.interior.liveriesPatched, rel));
        // And backed up under a name built from that same UTF-8, not a mangled one.
        CHECK(Exists(fa.backupDir() / "liveries" /
                     fsutil::PathFromUtf8(FlatBackupName(rel))));
    }

    actions::Uninstall(o, gLog);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK_EQ(Read(textures[i]), std::string("LIVERY OVERRIDE ") + names[i]);
    }
}

TEST("interior: uninstall does not recreate a livery the user has since deleted") {
    // ⚠ AtomicWriteBytes creates every missing parent, so restoring
    // `liveries/<name>/objects/chairs_LIT.dds` into a livery that is gone would
    // bring the FOLDER back holding one texture — a ghost livery X-Plane lists and
    // ToLiss logs about, and one more entry in the livery index X-Plane keeps in the
    // aircraft prefs. The backup is kept (a renamed livery's owner may want it), the
    // folder's README stays to say what it is, and the step line says where.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    const fs::path liveryDir = fa.folder() / "liveries" / "Gone Airways";
    Write(liveryDir / "objects" / "chairs_LIT.dds", "LIVERY OVERRIDE");

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);
    CHECK(!Exists(liveryDir / "objects" / "chairs_LIT.dds"));

    std::error_code ec;
    fs::remove_all(liveryDir, ec);
    CHECK(!Exists(liveryDir));

    const std::vector<std::string> steps = actions::Uninstall(o, gLog);
    CHECK(!Exists(liveryDir));   // no ghost livery
    CHECK(AnyStep(steps, "no longer exists"));
    const fs::path kept =
        fa.backupDir() / "liveries" /
        fsutil::PathFromUtf8(FlatBackupName("liveries/Gone Airways/objects/chairs_LIT.dds"));
    CHECK(Exists(kept));                                   // the user's file is not thrown away
    CHECK(Exists(fa.backupDir() / backup::kReadmeName));   // and the folder says what it is
}

TEST("detect: an aircraft under a hangar named outside ASCII is found and described in UTF-8") {
    // detect.cpp spelled `Aircraft::folder` — the hangar-relative path all three
    // front-ends print — with generic_string() too, so a hangar or aircraft folder
    // the ANSI code page could not spell THREW out of the scan, and the GUI had no
    // net under DetectAircraft: the installer simply went away.
    TempDir tmp;
    const fs::path root = tmp / "X-Plane 12";
    std::error_code ec;
    fs::create_directories(root / "Resources" / "plugins", ec);
    // ⚠ The literal is split before the `d`: a hex escape is greedy and
    // "\xB3d" would read as one (out-of-range) escape.
    const std::string hangar = "Hangar \xE2\x80\x93 \xC5\x81\xC3\xB3" "d\xC5\xBA";   // "Hangar – Łódź"
    const fs::path dir =
        root / "Aircraft" / fsutil::PathFromUtf8(hangar) / "ToLissA320_V1p3p2";
    Write(dir / "objects" / "lights_out320_XP12.obj", FakeAircraft::kOriginalObj);
    Write(dir / "skunkcrafts_updater.cfg",
          SkunkCfg("http://updates.toliss.com/aircraft-repositories/A320/",
                   "ToLiss A320", "v1.3.3"));

    const std::vector<detect::Aircraft> found = detect::DetectAircraft(U8(root));
    CHECK_EQ(found.size(), std::size_t(1));
    CHECK_EQ(found[0].airframe, std::string("a320"));
    CHECK_EQ(found[0].folder, hangar + "/ToLissA320_V1p3p2");
    CHECK_EQ(found[0].path, U8(dir));
}

TEST("interior: livery overrides in Objects/ and Liveries/ are found and restored") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    const fs::path capObjects =
        fa.folder() / "liveries" / "Airline A" / "Objects" / "chairs_LIT.dds";
    const fs::path capLiveries =
        fa.folder() / "Liveries" / "Airline B" / "objects" / "chairs_LIT.png";
    Write(capObjects, "OVERRIDE A");
    Write(capLiveries, "OVERRIDE B");

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);
    CHECK(!Exists(capObjects));
    CHECK(!Exists(capLiveries));

    actions::Uninstall(o, gLog);
    CHECK_EQ(Read(capObjects), std::string("OVERRIDE A"));
    CHECK_EQ(Read(capLiveries), std::string("OVERRIDE B"));
}

TEST("interior: objects/ next to Objects/ with the same file keeps both backups") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    const fs::path livery = fa.folder() / "liveries" / "Some Airline";
    const fs::path lower = livery / "objects" / "chairs_LIT.dds";
    const fs::path upper = livery / "Objects" / "chairs_LIT.dds";
    Write(lower, "LOWER");
    if (Exists(upper)) return;   // case-insensitive filesystem: one and the same file
    Write(upper, "UPPER");

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);
    CHECK(!Exists(lower));
    CHECK(!Exists(upper));

    actions::Uninstall(o, gLog);
    CHECK_EQ(Read(lower), std::string("LOWER"));
    CHECK_EQ(Read(upper), std::string("UPPER"));
}

TEST("interior: a Liveries/ symlink onto liveries/ does not process a file twice") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    const fs::path liveryTex =
        fa.folder() / "liveries" / "Some Airline" / "objects" / "chairs_LIT.dds";
    Write(liveryTex, "LIVERY OVERRIDE");
    std::error_code se;
    fs::create_directory_symlink(fa.folder() / "liveries", fa.folder() / "Liveries", se);
    if (se) return;   // no symlink privilege, or a case-insensitive filesystem

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);
    CHECK(!Exists(liveryTex));
    CHECK_EQ(manifest::Read(U8(fa.objects())).interior.liveriesPatched.size(),
             std::size_t{1});

    actions::Uninstall(o, gLog);
    CHECK_EQ(Read(liveryTex), std::string("LIVERY OVERRIDE"));
}

TEST("interior: an airframe without it is refused, not silently skipped") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path(), "a339", "ToLissA339_V1p0p4");
    actions::Options o = fa.Opts("stock");
    o.interior = true;
    const std::vector<std::string> steps = actions::Install(o, gLog);
    CHECK(AnyStep(steps, "Interior lighting not available"));
    CHECK(!Exists(fa.objects() / kInteriorObj));
}

// ─────────────────────────────────────────────────────────────────────────────
// the display-glow OBJ — added[], never backed_up[]
// ─────────────────────────────────────────────────────────────────────────────
TEST("screens: the OBJ is installed and ATTACHED to the .acf on a stock A3xx") {
    // Part of the BASE install, not an opt-in: it works on a stock cockpit.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);
    CHECK(AnyStep(steps, "display glow"));
    CHECK(Exists(fa.objects() / kScreensObj));

    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    CHECK(m.screens.installed);
    // ⚠ added[], NEVER backed_up[] — there is no stock counterpart to restore.
    CHECK(HasEntry(m.screens.added, kScreensObj));
    CHECK(!HasEntry(m.backedUp, kScreensObj));
    CHECK(HasEntry(m.screens.acfPatched, "ToLissA320.acf"));
    CHECK(Contains(Read(fa.folder() / "ToLissA320.acf"), kScreensObj));
}

TEST("screens: uninstall DETACHES the .acf and DELETES the OBJ") {
    // ⚠ Detach first. An `.acf` naming an OBJ that is gone is a missing-object
    // warning on every load; the reverse order leaves an attached-but-unused row
    // nobody notices.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const fs::path acf = fa.folder() / "ToLissA320.acf";
    Write(acf, StockAcf());

    actions::Install(fa.Opts("stock"), gLog);
    actions::Uninstall(fa.Opts("stock"), gLog);

    CHECK(!Exists(fa.objects() / kScreensObj));
    CHECK(!Contains(Read(acf), kScreensObj));
}

TEST("acf variants: an install writes the XP12 pair and leaves the XP11 pair") {
    // ⚠ NOTHING PHOTON BUILDS IS FOR X-PLANE 11 — the exterior OBJ is literally
    // `lights_out3xx_XP12.obj` — so an edit to a file only that sim loads has no
    // reader. Both patchers are covered here in one install, because they are two
    // independent call sites of the same scope rule and either could regress alone.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const fs::path xp12 = fa.folder() / "ToLissA320.acf";
    const fs::path xp12sd = fa.folder() / "ToLissA320_StdDef.acf";
    const fs::path xp11 = fa.folder() / "ToLissA320_XP11.acf";
    Write(xp12, StockAcf(1200));
    Write(xp12sd, StockAcf(1200));
    Write(xp11, StockAcf(1100));
    const std::string stockXp11 = Read(xp11);

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    // ⚠ `_StdDef` IS IN, and that is not an accident of the stamp: X-Plane 12 loads
    // it, so a user who flies the standard-definition variant must get the mod.
    CHECK(patch_acf::IsPatched(Read(xp12)));
    CHECK(patch_acf::IsPatched(Read(xp12sd)));
    CHECK(patch_acf_screens::IsAttached(Read(xp12)));
    CHECK(patch_acf_screens::IsAttached(Read(xp12sd)));
    // The XP11 variant is untouched, byte for byte.
    CHECK_EQ(Read(xp11), stockXp11);

    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    CHECK(!HasEntry(m.screens.acfPatched, "ToLissA320_XP11.acf"));
    CHECK(!HasEntry(m.interior.acfPatched, "ToLissA320_XP11.acf"));
}

TEST("acf variants: an UNINSTALL still cleans an XP11 file an older Photon wrote") {
    // ⚠ THE ASYMMETRY IS DELIBERATE — write to the new place, clean up both, the
    // same rule the backup folder follows. Photon <= 0.8.4 patched all four
    // variants. An uninstall scoped to XP12 would leave that file with the cockpit
    // spot block still disabled and an `_obja` row naming `lights_screens.obj` — a
    // file this very uninstall deletes, so the leftover is a missing-object warning
    // on every load of a variant nothing will ever revisit.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    const fs::path xp12 = fa.folder() / "ToLissA320.acf";
    const fs::path xp11 = fa.folder() / "ToLissA320_XP11.acf";
    Write(xp12, StockAcf(1200));
    Write(xp11, StockAcf(1100));

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    // Now stand in for the older installer: patch the XP11 file the way it did.
    int changed = 0;
    Write(xp11, patch_acf_screens::PatchText(
                    patch_acf::PatchText(Read(xp11), changed), changed));
    CHECK(patch_acf::IsPatched(Read(xp11)));
    CHECK(patch_acf_screens::IsAttached(Read(xp11)));

    const std::vector<std::string> steps = actions::Uninstall(o, gLog);

    CHECK(!patch_acf::IsPatched(Read(xp11)));
    CHECK(!patch_acf_screens::IsAttached(Read(xp11)));
    CHECK(!patch_acf::IsPatched(Read(xp12)));
    CHECK(!patch_acf_screens::IsAttached(Read(xp12)));
    // ⚠ AND THE COUNT IS OF FILES CHANGED, NOT FILES VISITED. The revert walks all
    // four variants; here two of them held our edits, and a step line saying "4"
    // against an install that said "2" reads as one of the two being wrong.
    CHECK(AnyStep(steps, "Detached the display-glow OBJ from 2 .acf file(s)"));
    CHECK(AnyStep(steps, "Restored stock cockpit spot lights in 2 .acf file(s)"));
}

TEST("screens: a DRY RUN of the .acf attachment writes nothing") {
    // Ported from tests/test_screens.py's AcfDryRunTests, which drove the Python
    // patcher. Attaching and detaching are covered as text transforms in
    // core_tests.cpp; this is the one case about the FILE.
    TempDir tmp;
    const fs::path acf = tmp.path() / "aircraft" / "a320.acf";
    Write(acf, StockAcf());
    const std::string original = Read(acf);

    const patch_acf_screens::RunResult res =
        patch_acf_screens::Run(U8(acf.parent_path()), /*reverse=*/false,
                               /*dryRun=*/true);
    CHECK_EQ(res.touched.size(), std::size_t(1));   // it reports what it WOULD do
    CHECK_EQ(Read(acf), original);                  // and does none of it
}

// ⚠ THE FAILURE THIS CATCHES DRAWS PERFECTLY. Every airframe writes the same
// FILENAME into its own objects/ folder, so installing the A320's six positions
// onto an A330-900 leaves a file that is present, correctly attached, correctly
// listed in the manifest, and lighting six places nobody is sitting. Nothing short
// of reading the OBJ's contents can tell the two apart, which is why the payload
// stubs name their airframe and why this asserts on that name.
TEST("screens: the a339 gets ITS OWN OBJ, not the A3xx one") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path(), "a339", "ToLissA339_V1p0p4");
    // Its cockpit-lighting row is the frame ours is copied from — there is no
    // lights_inn.obj on this airframe, which is what the template LIST is for.
    Write(fa.folder() / "A330-900.acf",
          std::string("I\r\nACF\r\n"
                      "P _obja/0/_v10_att_file_stl Fuselage_Fwd.obj\r\n"
                      "P _obja/0/_v10_att_y_acf_prt_ref -3.000000000\r\n"
                      "P _obja/1/_obj_hide_dataref AirbusFBW/ObjectKill\r\n"
                      "P _obja/1/_v10_att_file_stl CockpitLighting_XP12.obj\r\n"
                      "P _obja/1/_v10_att_y_acf_prt_ref -3.000000000\r\n"
                      "P _obja/count 2\r\n"));

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);
    CHECK(AnyStep(steps, "display glow"));
    CHECK(Exists(fa.objects() / kScreensObj));
    CHECK(Contains(Read(fa.objects() / kScreensObj), "# screens a339"));
    CHECK(!Contains(Read(fa.objects() / kScreensObj), "# screens a320"));

    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    CHECK(m.screens.installed);
    CHECK(HasEntry(m.screens.added, kScreensObj));      // added[], never backed_up[]
    CHECK(!HasEntry(m.backedUp, kScreensObj));
    CHECK(HasEntry(m.screens.acfPatched, "A330-900.acf"));

    // ...and it comes back out again, both halves.
    actions::Options o = fa.Opts("stock");
    actions::Uninstall(o, gLog);
    CHECK(!Exists(fa.objects() / kScreensObj));
    CHECK(!patch_acf_screens::IsAttached(Read(fa.folder() / "A330-900.acf")));
}

// ─────────────────────────────────────────────────────────────────────────────
// the manifest is the ONLY thing uninstall works from
// ─────────────────────────────────────────────────────────────────────────────
TEST("manifest: a key this build does not model survives an install round trip") {
    // ⚠ A user who installed with a newer build and uninstalls with an older one
    // must not have that build's bookkeeping silently dropped.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Install(fa.Opts("stock"), gLog);

    // ⚠ The manifest lives INSIDE the backup folder, beside the files it accounts
    // for — so a user who deletes "Photon Backup Files" takes the bookkeeping with
    // the backups rather than leaving a manifest pointing at nothing.
    const fs::path mf = fs::path(fsutil::PathFromUtf8(manifest::PathFor(U8(fa.objects()))));
    std::string json = Read(mf);
    const std::size_t brace = json.find('{');
    json.insert(brace + 1, "\"future_axis\": {\"installed\": true}, ");
    Write(mf, json);

    actions::Install(fa.Opts("stock"), gLog);
    CHECK(Contains(Read(mf), "future_axis"));
}


// ─────────────────────────────────────────────────────────────────────────────
// wingmod — which wing mod is DRAWING, not which one has files lying around
//
// ⚠ EVERY FIXTURE BELOW IS BUILT TO LOOK INSTALLED FROM A FOLDER LISTING. That is
// the state a real machine is in: the A320 these cases were modelled on carries
// `RealWings320/`, `Durantula_ToLiss_Wingflex_V1.3/`, `wingL.obj.durantula.bak`
// and `a320.acf.durantula.bak`, and is running stock wings. A check that answers
// from `fs::exists` passes every one of these tests by accident and is wrong about
// every real aircraft.
// ─────────────────────────────────────────────────────────────────────────────

// One `_obja` row per name, then the count. `count` defaults to "all of them";
// pass a smaller one to model rows past the end, which X-Plane never reads.
std::string WingAcf(const std::vector<std::string>& attachments,
                    int count = -1, int formatVersion = 1200) {
    std::string t = "I\r\n" + std::to_string(formatVersion) + " Version\r\nACF\r\n";
    for (std::size_t i = 0; i < attachments.size(); ++i) {
        const std::string n = std::to_string(i);
        t += "P _obja/" + n + "/_v10_att_file_stl " + attachments[i] + "\r\n";
        t += "P _obja/" + n + "/_v10_att_y_acf_prt_ref 0.000000000\r\n";
    }
    t += "P _obja/count " +
         std::to_string(count < 0 ? static_cast<int>(attachments.size()) : count) +
         "\r\n";
    return t;
}

// A wing OBJ with `stock` untouched flex chains and `converted` Durantula ones.
// ⚠ THE CONVERTED FILE KEEPS `anim/winglex` LINES, and that is not sloppiness in
// the fixture: a real `wingL.obj` has seven of them and Durantula's manual
// replaces three, so "contains anim/winglex" is true of both states and can only
// ever answer the negative case. A fixture that dropped them would let a
// `stock ? …` test pass against a detector that has it backwards.
std::string WingObj(int stock, int converted) {
    std::string t = "I\n800\nOBJ\n\nPOINT_COUNTS\t0\t0\t0\t0\n";
    for (int i = 0; i < stock; ++i) {
        t += "\tANIM_rotate_begin\t0\t0\t-1\t";
        t += wingmod::kStockFlexRef;
        t += "\n";
    }
    for (int i = 0; i < converted; ++i) {
        t += "\tANIM_rotate_begin\t0\t0\t1\t";
        t += wingmod::kDurantulaFlexRef;
        t += "[" + std::to_string(2 + i) + "]\n";
    }
    return t;
}

// A stock A320: `.acf` attaches the aircraft's own wings, both OBJs unmodified.
void MakeStockWings(const FakeAircraft& fa) {
    Write(fa.folder() / "a320.acf",
          WingAcf({"fuselage.obj", "wingL.obj", "wingR.obj", "wings_glass.obj"}));
    Write(fa.objects() / "wingL.obj", WingObj(7, 0));
    Write(fa.objects() / "wingR.obj", WingObj(7, 0));
}

bool AnyText(const std::vector<std::string>& v, const std::string& needle) {
    for (const std::string& s : v) {
        if (Contains(s, needle)) return true;
    }
    return false;
}

TEST("wingmod: a stock aircraft reads as stock, mod folders and all") {
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    MakeStockWings(fa);
    // Everything a reverted install leaves behind, and none of it means a thing.
    Write(fa.objects() / "RealWings320" / "MainNEO.obj", "OBJ\n");
    Write(fa.objects() / "wingL.obj.durantula.bak", WingObj(7, 3));
    Write(fa.folder() / "a320.acf.durantula.bak", WingAcf({"wingL.obj"}));
    Write(fa.folder() / "Durantula_ToLiss_Wingflex_V1.3" / "flaps_new_NEO.obj",
          WingObj(0, 3));

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK(r.determined);
    CHECK_EQ(r.wing, std::string(wingmod::kStock));
    CHECK(r.Healthy());
    // The dormant RealWings folder is worth SAYING and must not be a problem.
    CHECK(AnyText(r.Texts(wingmod::Severity::Note), "no .acf attaches it"));
}

TEST("wingmod: Durantula is read from the DRIVER in the aircraft's own wing OBJ") {
    // Its install is a find-and-replace inside `wingL.obj` / `wingR.obj`; the
    // attachment table is untouched, so nothing about the `.acf` changes at all.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    MakeStockWings(fa);
    Write(fa.objects() / "wingL.obj", WingObj(4, 3));
    Write(fa.objects() / "wingR.obj", WingObj(4, 3));

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK_EQ(r.wing, std::string(wingmod::kDurantula));
    CHECK(r.Healthy());
}

TEST("wingmod: an UNEVEN Durantula paste is a problem, not a verdict") {
    // Six replacement blocks done by hand, three per wing. Miss one and that wing
    // keeps ToLiss's own flex while the other uses the mod's — which looks like
    // nothing on the ground.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    MakeStockWings(fa);
    Write(fa.objects() / "wingL.obj", WingObj(4, 3));
    Write(fa.objects() / "wingR.obj", WingObj(5, 2));

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK_EQ(r.wing, std::string(wingmod::kDurantula));
    CHECK(!r.Healthy());
    CHECK(AnyText(r.Texts(wingmod::Severity::Problem), "unevenly"));
}

TEST("wingmod: a wing left entirely unconverted is a problem") {
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    MakeStockWings(fa);
    Write(fa.objects() / "wingL.obj", WingObj(4, 3));   // done
    Write(fa.objects() / "wingR.obj", WingObj(7, 0));   // never touched

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK_EQ(r.wing, std::string(wingmod::kDurantula));
    CHECK(!r.Healthy());
    CHECK(AnyText(r.Texts(wingmod::Severity::Problem), "wingR.obj"));
}

TEST("wingmod: RealWings is read from the ATTACHMENT TABLE, never from the OBJ") {
    // It replaces the geometry wholesale: the aircraft's own `wingL.obj` stays on
    // disk, unmodified and undrawn. Reading it would report stock forever.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "a320.acf",
          WingAcf({"fuselage.obj", "RealWings320/MainNEO.obj",
                   "RealWings320/GlassNEO.obj"}));
    Write(fa.objects() / "wingL.obj", WingObj(7, 0));
    Write(fa.objects() / "wingR.obj", WingObj(7, 0));
    Write(fa.objects() / "RealWings320" / "MainNEO.obj", "OBJ\n");
    Write(fa.objects() / "RealWings320" / "GlassNEO.obj", "OBJ\n");

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK_EQ(r.wing, std::string(wingmod::kRealWings));
    CHECK(r.Healthy());
}

TEST("wingmod: RealWings BESIDE the stock wings is two sets of wings") {
    // Step 3 of the mod's own instructions is to clear the stock rows. Skipping it
    // leaves both drawing in the same place.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "a320.acf",
          WingAcf({"wingL.obj", "wingR.obj", "RealWings320/MainNEO.obj"}));
    Write(fa.objects() / "wingL.obj", WingObj(7, 0));
    Write(fa.objects() / "wingR.obj", WingObj(7, 0));
    Write(fa.objects() / "RealWings320" / "MainNEO.obj", "OBJ\n");

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK_EQ(r.wing, std::string(wingmod::kRealWings));
    CHECK(!r.Healthy());
    CHECK(AnyText(r.Texts(wingmod::Severity::Problem), "both sets of wings"));
}

TEST("wingmod: a RealWings row PAST _obja/count is attached and never read") {
    // ⚠ The hardest wing-mod failure to see by eye: every instruction the user
    // followed IS in the file. X-Plane reads rows 0..count-1 and stops.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "a320.acf",
          WingAcf({"fuselage.obj", "RealWings320/MainNEO.obj"}, /*count=*/1));
    Write(fa.objects() / "RealWings320" / "MainNEO.obj", "OBJ\n");

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK(!r.Healthy());
    CHECK(AnyText(r.Texts(wingmod::Severity::Problem), "past _obja/count"));
}

TEST("wingmod: a RealWings object named but not on disk is a problem") {
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "a320.acf",
          WingAcf({"fuselage.obj", "RealWings320/MainNEO.obj"}));
    // No RealWings320/ folder at all — the Plane Maker edit outlived the files.

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK_EQ(r.wing, std::string(wingmod::kRealWings));
    CHECK(!r.Healthy());
    CHECK(AnyText(r.Texts(wingmod::Severity::Problem), "not in objects/"));
}

TEST("wingmod: the four .acf variants must AGREE") {
    // ⚠ The most likely RealWings mis-install there is — its instructions are a
    // Plane Maker session on ONE file, and a ToLiss folder holds four. Photon
    // installs one `lights_out` for all of them, so this cannot be papered over.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "a320.acf",
          WingAcf({"RealWings320/MainNEO.obj"}));
    Write(fa.folder() / "a320_StdDef.acf",
          WingAcf({"wingL.obj", "wingR.obj"}));
    Write(fa.objects() / "RealWings320" / "MainNEO.obj", "OBJ\n");
    Write(fa.objects() / "wingL.obj", WingObj(7, 0));
    Write(fa.objects() / "wingR.obj", WingObj(7, 0));

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK(!r.agreed);
    CHECK(!r.Healthy());
    CHECK(AnyText(r.Texts(wingmod::Severity::Problem), "do not agree"));
    // A tie answers with the FIRST file in sorted order — the plain `a320.acf`,
    // which is the one the mod's instructions name and the one people fly.
    CHECK_EQ(r.wing, std::string(wingmod::kRealWings));
}

TEST("wingmod: the XP11 variants are not asked, so RealWings does not 'disagree'") {
    // ⚠ THE BUG THIS FIXES, REPORTED 2026-08-15. RealWings' install is a Plane
    // Maker session on ONE `.acf`, and a ToLiss folder holds four — so a correct,
    // fully working RealWings aircraft was reported as "its .acf variants do not
    // agree", naming a file X-Plane 12 never loads as the dissenter. A Problem the
    // user cannot act on, on an aeroplane where nothing is wrong.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "a320.acf", WingAcf({"RealWings320/MainNEO.obj"}, -1, 1200));
    Write(fa.folder() / "a320_StdDef.acf",
          WingAcf({"RealWings320/MainNEO.obj"}, -1, 1200));
    // Stock wings, exactly as RealWings' instructions leave them.
    Write(fa.folder() / "a320_XP11.acf", WingAcf({"wingL.obj", "wingR.obj"}, -1, 1100));
    Write(fa.folder() / "a320_XP11_StdDef.acf",
          WingAcf({"wingL.obj", "wingR.obj"}, -1, 1100));
    Write(fa.objects() / "RealWings320" / "MainNEO.obj", "OBJ\n");
    Write(fa.objects() / "wingL.obj", WingObj(7, 0));
    Write(fa.objects() / "wingR.obj", WingObj(7, 0));

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK_EQ(r.wing, std::string(wingmod::kRealWings));
    CHECK(r.determined);
    CHECK(r.agreed);
    CHECK(r.Healthy());
    // ⚠ And no file is NAMED either — the "something replaced the wings" Note is
    // per file, so an unread variant must not leak into the report another way.
    CHECK(!AnyText(r.Texts(wingmod::Severity::Note), "_XP11"));
    CHECK(!AnyText(r.Texts(wingmod::Severity::Problem), "_XP11"));
}

TEST("wingmod: a disagreement inside the XP12 pair is STILL reported") {
    // ⚠ THE HALF THAT MUST NOT GO WITH IT. `_StdDef` is loaded by X-Plane 12, so
    // "the main .acf has RealWings and the StdDef one does not" is a real
    // mis-install with a real consequence — whichever variant you load decides
    // which wings you get, and one Photon build cannot be right for both.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "a320.acf", WingAcf({"RealWings320/MainNEO.obj"}, -1, 1200));
    Write(fa.folder() / "a320_StdDef.acf",
          WingAcf({"wingL.obj", "wingR.obj"}, -1, 1200));
    Write(fa.folder() / "a320_XP11.acf", WingAcf({"wingL.obj", "wingR.obj"}, -1, 1100));
    Write(fa.objects() / "RealWings320" / "MainNEO.obj", "OBJ\n");
    Write(fa.objects() / "wingL.obj", WingObj(7, 0));
    Write(fa.objects() / "wingR.obj", WingObj(7, 0));

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK(!r.agreed);
    CHECK(!r.Healthy());
    CHECK(AnyText(r.Texts(wingmod::Severity::Problem), "do not agree"));
    CHECK(AnyText(r.Texts(wingmod::Severity::Problem), "_StdDef"));
    // ...and the disagreement names only the files that were read.
    CHECK(!AnyText(r.Texts(wingmod::Severity::Problem), "_XP11"));
}

TEST("wingmod: the a339 answers stock without reading anything") {
    // No wing mod exists for it, so there is no wrong answer to find — and
    // `RealWingsDir` is empty there, which would otherwise make every predicate
    // vacuously false and the verdict "undetermined" on the one airframe where
    // stock is the only possibility there has ever been.
    TempDir tmp;
    FakeAircraft fa(tmp.path(), "a339", "ToLissA339_V1p0p4");
    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a339");
    CHECK(r.determined);
    CHECK_EQ(r.wing, std::string(wingmod::kStock));
    CHECK(r.Healthy());
}

TEST("wingmod: no readable .acf is UNDETERMINED, never a guess of stock") {
    // Reporting stock here would turn "I could not tell" into a claim, and the
    // install would then warn a Durantula user that they picked wrong.
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK(!r.determined);
    CHECK(r.wing.empty());
}

TEST("wingmod: wings replaced by something UNRECOGNIZED says so, not 'stock'") {
    // RealWings under a folder the user renamed, or a mod Photon has never heard
    // of. Guessing which of the other forty attachments is a wing would be
    // speculation; "these are not ToLiss's wings" is a fact, and it stops
    // "undetermined" reading as "nothing to see here".
    TempDir tmp;
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "a320.acf",
          WingAcf({"fuselage.obj", "MyWingPack/Main.obj"}));

    const wingmod::Result r = wingmod::Detect(U8(fa.folder()), "a320");
    CHECK(!r.determined);
    CHECK(AnyText(r.Texts(wingmod::Severity::Note), "does not recognize"));
}

TEST("wingmod: a name-alike folder in objects/ is not the mod") {
    // ⚠ Segment-wise, never `find()`. `RealWings320_old.obj` sitting in objects/
    // contains the folder name as a substring and is a stock aircraft's OBJ.
    CHECK(wingmod::IsUnderDir("RealWings320/Main.obj", "RealWings320"));
    CHECK(wingmod::IsUnderDir("realwings320\\Main.obj", "RealWings320"));
    CHECK(!wingmod::IsUnderDir("RealWings320_old.obj", "RealWings320"));
    CHECK(!wingmod::IsUnderDir("objects/RealWings320/Main.obj", "RealWings320"));
}

TEST("wingmod: the A321's wing OBJs are named differently and still match") {
    // `wing321L.obj` / `wing321R.obj`, not `wingL.obj` — a hard-coded pair of
    // names would report every A321 as undetermined.
    CHECK(wingmod::IsStockWingObj("wingL.obj"));
    CHECK(wingmod::IsStockWingObj("wing321R.obj"));
    // Glass is stock wing geometry but carries no flex chain to classify.
    CHECK(!wingmod::IsStockWingObj("wings_glass.obj"));
    CHECK(wingmod::IsStockWingGlassObj("wings_glass.obj"));
    // RealWings' own OBJs must not be mistaken for the aircraft's.
    CHECK(!wingmod::IsStockWingObj("RealWings320/MainNEO.obj"));
    CHECK(!wingmod::IsStockWingObj("fuselage.obj"));
}

TEST("wingmod: install WARNS on a mismatch and installs what was asked anyway") {
    // ⚠ THE CHECK REPORTS; IT NEVER SUBSTITUTES. Silently installing a different
    // variant than the one on the screen the user clicked through would be
    // unexplainable — and wrong exactly when the detection is wrong.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    MakeStockWings(fa);
    Write(fa.objects() / "wingL.obj", WingObj(4, 3));
    Write(fa.objects() / "wingR.obj", WingObj(4, 3));

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);
    CHECK(AnyStep(steps, "running Durantula wings"));
    // …and the stock OBJ is what landed, exactly as asked.
    CHECK(Contains(Read(fa.objPath()), "payload obj a320 stock"));
}

TEST("wingmod: a matching wing variant adds no warning to the install") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    MakeStockWings(fa);

    const std::vector<std::string> steps = actions::Install(fa.Opts("stock"), gLog);
    CHECK(!AnyStep(steps, "but you chose"));
}


// --- progress ---------------------------------------------------------------
// The cost model and the measurements behind it live in core/progress.h.

TEST("progress: an ordinary install reports from its first phase, not its last") {
    // The regression this whole module exists for. Before, the only call site was
    // inside the interior texture loop, so this exact run - the common one, and the
    // only one available on the A330-900 - reported zero times.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    ProgressLog prog;
    actions::Options o = fa.Opts("stock");
    prog.AttachTo(o);

    actions::Install(o, gLog);

    CHECK(!prog.fractions.empty());
    CHECK(prog.SawStep("Plugin"));
    CHECK(prog.SawStep("Exterior lights"));
    // It must MOVE, not merely fire: a run that reports 0.0 every time is the old
    // behavior wearing a callback.
    CHECK(prog.Last() > 0.0);
}

TEST("progress: the fraction never goes backwards") {
    // A bar that retreats reads as a bug in whatever step was running. `Plan` makes
    // this structural - `Within` only moves the CURRENT step and takes a max - but
    // the property is the point, so it is checked over a real run.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    ProgressLog prog;
    actions::Options o = fa.Opts("stock");
    o.interior = true;
    prog.AttachTo(o);

    actions::Install(o, gLog);

    CHECK(prog.fractions.size() > 1);
    for (std::size_t i = 1; i < prog.fractions.size(); ++i) {
        CHECK(prog.fractions[i] >= prog.fractions[i - 1]);
    }
    for (double f : prog.fractions) {
        CHECK(f >= 0.0);
        CHECK(f <= 1.0);
    }
}

TEST("progress: every phase the plan priced is one the run enters") {
    // HALF THE TYPO GUARD, by arithmetic: a step that is priced but never entered is
    // never banked, while still sitting in the denominator, so the run ends short of
    // 1.0. Renaming one `Begin` and not its `Add` fails here.
    //
    // The OTHER half - a step the run enters that the plan never priced - is NOT
    // visible from the fraction and has its own test below. It is missing from the
    // denominator too, so the arithmetic still lands on exactly 1.000. That is not a
    // guess: this test was written believing it covered both, and it passed against
    // a mutation that deleted the glow step's `plan.Add`.
    //
    // A phase that forgets its `Finish` is NOT a bug and is not tested for -
    // `Plan::Begin` banks the step it is leaving, so only the last step in a run
    // needs its own `Finish`, and it has one.
    for (bool interior : {false, true}) {
        TempDir tmp;
        FakePayload pay(tmp / "payload");
        FakeAircraft fa(tmp.path());
        ProgressLog prog;
        actions::Options o = fa.Opts("stock");
        o.interior = interior;
        prog.AttachTo(o);

        actions::Install(o, gLog);
        CHECK(prog.Last() > 0.999);
    }
}

TEST("progress: no phase enters a step the plan never priced") {
    // THE OTHER HALF, and it needs a hook because the numbers cannot show it - see
    // progress.h. Every branch of a real run is walked with the hook armed; any call
    // at all is a phase whose `Begin` has no matching `Add`, which in production is
    // a silent dead spot in the bar.
    std::vector<std::string> unknown;
    progress::SetUnknownStepHook(
        [&unknown](const std::string& n) { unknown.push_back(n); });

    {
        TempDir tmp;
        FakePayload pay(tmp / "payload");
        // Every airframe, both wing branches that exist, cockpit mod on and off, and
        // the uninstall - the steps differ per branch and an unpriced one only shows
        // up on the branch that enters it.
        for (const Airframe& af : Airframes()) {
            for (const std::string& wing : WingsFor(af.key)) {
                for (bool interior : {false, true}) {
                    FakeAircraft fa(tmp.path(), af.key,
                                    std::string("ToLiss_") + af.key + "_" + wing +
                                        (interior ? "_int" : ""));
                    actions::Options o = fa.Opts(wing);
                    o.interior = interior;
                    o.progress = &ProgressLog::Callback;
                    ProgressLog sink;
                    o.progressUserData = &sink;
                    actions::Install(o, gLog);
                    actions::Uninstall(o, gLog);
                }
            }
        }
        // ⚠ AND THE UPGRADE BRANCH, which no loop above reaches: the move out of
        // `objects/` only runs on an aircraft that still has the old folder,
        // and a step entered on a branch the walk never takes is exactly the dead
        // spot this hook exists to catch.
        for (bool dry : {false, true}) {
            FakeAircraft fa(tmp.path(), "a320",
                            std::string("ToLiss_legacy_") + (dry ? "dry" : "wet"));
            actions::Options o = fa.Opts("stock");
            ProgressLog sink;
            o.progress = &ProgressLog::Callback;
            o.progressUserData = &sink;
            actions::Install(o, gLog);
            MakeLegacyLayout(fa);
            o.dryRun = dry;
            actions::Install(o, gLog);
            CHECK(sink.SawStep("Backup folder"));
            CHECK(sink.Last() > 0.999);      // priced AND entered, so it still lands
        }
    }

    progress::SetUnknownStepHook(nullptr);
    for (const std::string& n : unknown) {
        std::cout << "    unpriced step entered: " << n << std::endl;
    }
    CHECK(unknown.empty());
}

TEST("progress: an uninstall is planned too, and also completes") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    actions::Options in = fa.Opts("stock");
    in.interior = true;
    actions::Install(in, gLog);

    ProgressLog prog;
    actions::Options out = fa.Opts("stock");
    prog.AttachTo(out);
    actions::Uninstall(out, gLog);

    CHECK(!prog.fractions.empty());
    CHECK(prog.SawStep("Restoring originals"));
    CHECK(prog.Last() > 0.999);
}

TEST("progress: only the airframe with a glow map is charged for the scan") {
    // THE REASON THE PLAN IS PER RUN. Reading every `.obj` in objects/ is ~97% of an
    // A330-900 install and 0% of an A320's, because `GlowRedirect()` has one entry.
    // A shared weight table would be off by a factor of twenty on one of them
    // whichever way it was tuned.
    TempDir tmp;
    FakePayload pay(tmp / "payload");

    FakeAircraft a320(tmp.path(), "a320", "ToLissA320_V1p3p2");
    ProgressLog p320;
    actions::Options o320 = a320.Opts("stock");
    p320.AttachTo(o320);
    actions::Install(o320, gLog);
    CHECK(!p320.SawStep("Skin glow"));

    FakeAircraft a339(tmp.path(), "a339", "ToLissA339_V1p0p4");
    ProgressLog p339;
    actions::Options o339 = a339.Opts("stock");
    p339.AttachTo(o339);
    actions::Install(o339, gLog);
    CHECK(p339.SawStep("Skin glow"));
    CHECK(p339.Last() > 0.999);
}

TEST("progress: a plan with nothing in it reports 0, never 1") {
    // An empty plan means "nothing is known", not "everything is done". Reporting
    // 1.0 there would put a full bar on screen before the work started - the same
    // lie as the empty bar it replaced, told the other way round.
    progress::Plan empty;
    CHECK(empty.Empty());
    CHECK_EQ(empty.Fraction(), 0.0);

    progress::Plan zero;
    zero.Add("nothing", 0.0);
    CHECK_EQ(zero.Fraction(), 0.0);
}

TEST("progress: a step's fraction is clamped and can only advance") {
    progress::Plan plan;
    plan.Add("a", 100.0);
    plan.Add("b", 100.0);

    plan.Begin("a");
    plan.Within(0.5);
    CHECK_EQ(plan.Fraction(), 0.25);
    // Backwards within a step is ignored - a patcher reporting its files out of
    // order must not walk the bar back.
    plan.Within(0.1);
    CHECK_EQ(plan.Fraction(), 0.25);
    // Out of range is clamped, not wrapped or trusted.
    plan.Within(9.0);
    CHECK_EQ(plan.Fraction(), 0.5);
    plan.Finish();
    CHECK_EQ(plan.Fraction(), 0.5);

    plan.Begin("b");
    plan.Within(1.0);
    plan.Finish();
    CHECK_EQ(plan.Fraction(), 1.0);
}

TEST("progress: an unknown step name cannot corrupt the fraction") {
    // Belt and braces for the guard above: a mistyped name loses its own progress
    // and nothing else. It must never bank another step's estimate or throw.
    progress::Plan plan;
    plan.Add("real", 100.0);
    plan.Begin("typo");
    plan.Within(1.0);
    plan.Finish();
    CHECK_EQ(plan.Fraction(), 0.0);
    plan.Begin("real");
    plan.Finish();
    CHECK_EQ(plan.Fraction(), 1.0);
}

TEST("progress: entering a step banks the one before it") {
    // Callers that walk Begin -> Begin without a Finish still get a monotonic bar.
    progress::Plan plan;
    plan.Add("a", 50.0);
    plan.Add("b", 50.0);
    plan.Begin("a");
    plan.Begin("b");
    CHECK_EQ(plan.Fraction(), 0.5);
}

TEST("progress: the plan is built from sizes and never reads the files") {
    // THE PROPERTY THAT MAKES PLANNING FREE. `BytesOfFilesWithExt` prices a 1.6 GB
    // folder without opening it; if it ever grew a read, planning would cost exactly
    // as much as the phase it is predicting.
    TempDir tmp;
    const fs::path d = tmp / "objs";
    Write(d / "one.obj", std::string(1000, 'x'));
    Write(d / "two.OBJ", std::string(2000, 'y'));
    Write(d / "skip.txt", std::string(4000, 'z'));
    Write(d / "nested" / "deep.obj", std::string(8000, 'w'));

    CHECK_EQ(progress::BytesOfFilesWithExt(U8(d), ".obj"), 3000u);
    // Recursion is opt-in and must match the phase being priced: patch_glow walks
    // one level, patch_realwings recurses.
    CHECK_EQ(progress::BytesOfFilesWithExt(U8(d), ".obj", true), 11000u);
    CHECK_EQ(progress::FileSizeOrZero(U8(d / "one.obj")), 1000u);
    CHECK_EQ(progress::FileSizeOrZero(U8(d / "nope.obj")), 0u);
}

// ─── the X-Plane-running matcher ─────────────────────────────────────────────
// ⚠ THE PLATFORM HALF IS UNTESTABLE (it enumerates live processes), so the RULE
// is split out and pinned here instead. This existed as `find("X-Plane") != npos`
// on Unix until 2026-08-15, which is why the negative cases below carry the
// weight: `ps -o comm=` prints the FULL PATH on macOS, so the old form matched
// every process running out of /Applications/X-Plane 12/.

TEST("detect: the three real X-Plane binaries are recognized") {
    CHECK(detect::IsXplaneProcessName("X-Plane.exe"));                    // Windows
    CHECK(detect::IsXplaneProcessName(
        "/Applications/X-Plane 12/X-Plane.app/Contents/MacOS/X-Plane"));  // macOS
    CHECK(detect::IsXplaneProcessName("X-Plane-x86_64"));                 // Linux
}

TEST("detect: the matcher is case- and whitespace-insensitive") {
    // `ps` pads its column and always leaves the newline on.
    CHECK(detect::IsXplaneProcessName("  x-plane  \n"));
    CHECK(detect::IsXplaneProcessName("X-PLANE.EXE\r\n"));
    CHECK(detect::IsXplaneProcessName("\tX-Plane\t"));
}

TEST("detect: a process merely living beside X-Plane does not match") {
    // ⚠ THE WHOLE POINT. Every one of these matched the old substring rule, and
    // on the GUI — which WAITS on this answer rather than only warning — a false
    // positive is an install that can never start.
    CHECK(!detect::IsXplaneProcessName("/Applications/X-Plane 12/Installer"));
    CHECK(!detect::IsXplaneProcessName("/Applications/X-Plane 12/X-Plane Installer"));
    CHECK(!detect::IsXplaneProcessName("X-Plane 12 Installer"));
    CHECK(!detect::IsXplaneProcessName("/opt/X-Plane/bin/log_tailer"));
    CHECK(!detect::IsXplaneProcessName("com.laminar.X-Plane.helper"));
}

TEST("detect: the hyphen rule admits Linux's suffix but not a space") {
    // `X-Plane-x86_64` must pass and `X-Plane 12 Installer` must not, which is
    // exactly why the prefix tested is `x-plane-` and never a bare `x-plane`.
    CHECK(detect::IsXplaneProcessName("X-Plane-x86_64"));
    CHECK(detect::IsXplaneProcessName("x-plane-anything"));
    CHECK(!detect::IsXplaneProcessName("x-plane 12"));
    CHECK(!detect::IsXplaneProcessName("xplane"));
    CHECK(!detect::IsXplaneProcessName("notx-plane"));
    CHECK(!detect::IsXplaneProcessName(""));
    CHECK(!detect::IsXplaneProcessName("   \n"));
}

// ─────────────────────────────────────────────────────────────────────────────
// integral lighting — the whole install, end to end
// ─────────────────────────────────────────────────────────────────────────────
TEST("integral: an install derives EVERY era, gates the OBJ and attaches the twins") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    GiveIntegralCockpit(fa);

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    // 1. EVERY era exists as a real file, and no two of them are the same file.
    // ⚠ Looped over `kEraCount` rather than named one by one: an era the install
    // silently skipped would leave the plugin offering a row whose branch draws
    // nothing, and a test naming two of three would not see it.
    std::vector<lit::Image> imgs;
    for (int e = 0; e < integral::kEraCount; ++e) {
        const std::string name = integral::EraNameFor(
            "text_LIT.png", static_cast<integral::Era>(e));
        const fs::path path = fa.objects() / name;
        CHECK(Exists(path));
        lit::Image img;
        std::string err;
        CHECK(image::LoadPng(path, img, err));
        // ⚠ Moved off stock. A profile that resolved to its neighbour would
        // produce identical files and a switch that does nothing — the same lie
        // `ProfileIsDefined` exists to prevent.
        CHECK(lit::LooksRecolored(img, lit::Texture::kPlacards));
        imgs.push_back(img);
    }
    for (std::size_t a = 0; a < imgs.size(); ++a)
        for (std::size_t b = a + 1; b < imgs.size(); ++b)
            CHECK(imgs[a].pixels != imgs[b].pixels);

    // 2. The stock OBJ is gated, in place, on the FIRST era — the fail-open one.
    const std::string lamps = Read(fa.objects() / "lamps.obj");
    CHECK(Contains(lamps, "ANIM_hide\t0.5\t2.5\tToLissPhoton/interior/integral"));
    CHECK(Contains(lamps, "TEXTURE_LIT\ttext_LIT.png"));

    // 3. Each twin is gated at every value but its own, and bound to its own
    //    texture.
    const std::string mid = Read(fa.objects() / "lamps_photon_newhal.obj");
    CHECK(Contains(mid, "ANIM_hide\t-0.5\t0.5\tToLissPhoton/interior/integral"));
    CHECK(Contains(mid, "ANIM_hide\t1.5\t2.5\tToLissPhoton/interior/integral"));
    CHECK(Contains(mid, "TEXTURE_LIT\ttext_LIT_photon_newhal.png"));
    const std::string twin = Read(fa.objects() / "lamps_photon_led.obj");
    CHECK(Contains(twin, "ANIM_hide\t-0.5\t1.5\tToLissPhoton/interior/integral"));
    CHECK(Contains(twin, "TEXTURE_LIT\ttext_LIT_photon_led.png"));

    // 4. …and attached, with the frame copied from its OWN source row — 20.75,
    //    the A320 datum, not `lights_inn.obj`'s 0.
    const std::string acf = Read(fa.folder() / "ToLissA320.acf");
    const int idx = acf_attach::FindObj(acf, "lamps_photon_led.obj");
    CHECK(idx >= 0);
    CHECK(idx < acf_attach::DeclaredCount(acf));
    const auto rows = acf_attach::AttachmentRows(acf);
    CHECK_EQ(fsutil::Trim(rows.at(idx).at("_v10_att_y_acf_prt_ref")),
             std::string("20.750000000"));
    // The knobs twin borrows its own row's datum, which is a different number.
    const int kidx = acf_attach::FindObj(acf, "knobs_photon_led.obj");
    CHECK(kidx >= 0);
    CHECK_EQ(fsutil::Trim(rows.at(kidx).at("_v10_att_y_acf_prt_ref")),
             std::string("31.500000000"));

    // 5. The bookkeeping: the twins are DELETED on uninstall, the originals
    //    RESTORED.
    const manifest::Manifest m = manifest::Read(U8(fa.objects()));
    for (int e = 1; e < integral::kEraCount; ++e) {
        const auto era = static_cast<integral::Era>(e);
        CHECK(HasEntry(m.interior.added, integral::EraNameFor("lamps.obj", era)));
        CHECK(HasEntry(m.interior.added,
                       integral::EraNameFor("text_LIT.png", era)));
    }
    CHECK(HasEntry(m.backedUp, "lamps.obj"));
    CHECK(HasEntry(m.backedUp, "text_LIT.png"));
}

TEST("integral: a reinstall derives from stock again, never from our own output") {
    // ⚠ THE COMPOUNDING TRAP, AND IT IS SILENT. The curve clips blue to zero, so
    // a second pass over our own output looks like a no-op while freezing the
    // result in as though it were stock. Byte equality is the only check that
    // fails when it happens.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    GiveIntegralCockpit(fa);

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);
    const std::string firstInc = Read(fa.objects() / "text_LIT.png");
    const std::string firstLed = Read(fa.objects() / "text_LIT_photon_led.png");
    const std::string firstObj = Read(fa.objects() / "lamps.obj");
    // ⚠ Captured, not asserted against a literal: the display-glow install
    // attaches a row of its own on this airframe, so the absolute count is that
    // feature's business. What this test owns is that a SECOND install adds
    // nothing.
    const int firstCount =
        acf_attach::DeclaredCount(Read(fa.folder() / "ToLissA320.acf"));

    actions::Install(o, gLog);
    CHECK_EQ(Read(fa.objects() / "text_LIT.png"), firstInc);
    CHECK_EQ(Read(fa.objects() / "text_LIT_photon_led.png"), firstLed);
    // ⚠ And the OBJ is not wrapped twice — a nested gate hides the branch
    // forever, invisibly, in a file nobody reads.
    CHECK_EQ(Read(fa.objects() / "lamps.obj"), firstObj);
    const std::string lamps = Read(fa.objects() / "lamps.obj");
    std::size_t gates = 0;
    for (std::size_t at = lamps.find("ToLissPhoton/interior/integral");
         at != std::string::npos;
         at = lamps.find("ToLissPhoton/interior/integral", at + 1)) {
        ++gates;
    }
    CHECK_EQ(gates, static_cast<std::size_t>(2));   // the comment line and the hide

    // The attachment table does not grow either.
    const std::string acf = Read(fa.folder() / "ToLissA320.acf");
    CHECK_EQ(acf_attach::DeclaredCount(acf), firstCount);
}

TEST("integral: uninstall restores the stock OBJ and texture and detaches the twin") {
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    GiveIntegralCockpit(fa);
    const std::string stockObj = Read(fa.objects() / "lamps.obj");
    const std::string stockLit = Read(fa.objects() / "text_LIT.png");

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);
    actions::Uninstall(o, gLog);

    CHECK_EQ(Read(fa.objects() / "lamps.obj"), stockObj);
    CHECK_EQ(Read(fa.objects() / "text_LIT.png"), stockLit);
    CHECK(!Exists(fa.objects() / "lamps_photon_led.obj"));
    CHECK(!Exists(fa.objects() / "text_LIT_photon_led.png"));
    CHECK(!Exists(fa.objects() / "knobs_photon_led.obj"));

    // ⚠ The rows go too. A row naming a file this same uninstall deleted makes
    // X-Plane log a missing attachment on every single load.
    const std::string acf = Read(fa.folder() / "ToLissA320.acf");
    CHECK_EQ(acf_attach::FindObj(acf, "lamps_photon_led.obj"), -1);
    CHECK_EQ(acf_attach::FindObj(acf, "knobs_photon_led.obj"), -1);
    CHECK_EQ(acf_attach::DeclaredCount(acf), 5);
    // …and every row that was always there is back at its ORIGINAL index. The
    // twins were inserted mid-table and shifted these up; the detach has to shift
    // them down again or the aircraft keeps a permanently renumbered table.
    CHECK_EQ(acf_attach::FindObj(acf, "knobs.obj"), 1);
    CHECK_EQ(acf_attach::FindObj(acf, "lights_inn.obj"), 2);
    CHECK_EQ(acf_attach::FindObj(acf, "lamps.obj"), 3);
    CHECK_EQ(acf_attach::FindObj(acf, "GlassInterior.obj"), 4);
}

TEST("integral: a twin draws BESIDE its source, not at the end of the table") {
    // ⚠ THE BUG THIS EXISTS FOR (2026-08-24, from a user report). The twins were
    // appended at the end with their source's frame copied — geometrically
    // perfect and visibly wrong, because X-Plane walks `_obja` in index order and
    // neither `lamps.obj` nor `knobs.obj` declares `ATTR_no_blend`. At the end of
    // the table they drew AFTER the aircraft's transparent glass instead of with
    // the rest of the flight deck, and the placard artwork showed through the
    // engine selector switches.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    GiveIntegralCockpit(fa);

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    const std::string acf = Read(fa.folder() / "ToLissA320.acf");
    const int knobs = acf_attach::FindObj(acf, "knobs.obj");
    const int knobsLed = acf_attach::FindObj(acf, "knobs_photon_led.obj");
    const int lamps = acf_attach::FindObj(acf, "lamps.obj");
    const int lampsLed = acf_attach::FindObj(acf, "lamps_photon_led.obj");
    const int glass = acf_attach::FindObj(acf, "GlassInterior.obj");

    // 1. ⚠ THE TWINS RUN IN ERA ORDER, CONTIGUOUSLY AFTER THEIR SOURCE. Each
    //    is inserted after the PREVIOUS era's object rather than after the
    //    source, which is what keeps them in order; inserting both after the
    //    source would reverse them, invisibly, since only one branch ever draws.
    for (const std::string& base : {std::string("lamps.obj"),
                                    std::string("knobs.obj")}) {
        const int src = acf_attach::FindObj(acf, base);
        CHECK(src >= 0);
        for (int e = 1; e < integral::kEraCount; ++e) {
            const std::string twinName =
                integral::EraNameFor(base, static_cast<integral::Era>(e));
            CHECK_EQ(acf_attach::FindObj(acf, twinName), src + e);
        }
    }

    // 2. ⚠ EVERY BRANCH DRAWS BEFORE THE GLASS. This is the assertion that
    //    fails on an appended twin, and the one the user actually saw.
    CHECK(lampsLed < glass);
    CHECK(knobsLed < glass);
    CHECK(acf_attach::FindObj(acf, "lamps_photon_newhal.obj") < glass);
    CHECK(acf_attach::FindObj(acf, "knobs_photon_newhal.obj") < glass);

    // 3. ⚠ AND THE PAIR'S OWN ORDER IS PRESERVED. Stock draws knobs before
    //    lamps; twins appended to the end came out lamps before knobs, which
    //    silently inverted the sort between them in the twin branches alone.
    CHECK(knobs < lamps);
    CHECK(knobsLed < lampsLed);
}

TEST("integral: a reinstall MOVES a twin that an older build appended") {
    // ⚠ WITHOUT THIS A REINSTALL CANNOT REPAIR THE BUG ABOVE. `InsertAfter` is
    // idempotent on an already-attached file — it returns the text unchanged —
    // so an aircraft carrying an end-of-table twin from the 2026-08-24 build
    // would have had the installer report success and move nothing, which reads
    // as "I reinstalled and it is still wrong".
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    GiveIntegralCockpit(fa);

    // Stand in for that build: attach the twin at the END, the old way.
    {
        std::string acf = Read(fa.folder() / "ToLissA320.acf");
        int ch = 0;
        acf = acf_attach::Attach(acf, "lamps_photon_led.obj",
                                 acf_attach::FindObj(acf, "lamps.obj"), ch);
        Write(fa.folder() / "ToLissA320.acf", acf);
        // …which is exactly the broken state: after the glass.
        CHECK(acf_attach::FindObj(acf, "lamps_photon_led.obj") >
              acf_attach::FindObj(acf, "GlassInterior.obj"));
    }

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    const std::string acf = Read(fa.folder() / "ToLissA320.acf");
    const int lamps = acf_attach::FindObj(acf, "lamps.obj");
    // ⚠ `lamps + 2`, behind the New Halogen twin: the eras are contiguous and
    // in order, so repairing a misplaced LED row means landing it after its
    // predecessor rather than after the source.
    CHECK_EQ(acf_attach::FindObj(acf, "lamps_photon_newhal.obj"), lamps + 1);
    CHECK_EQ(acf_attach::FindObj(acf, "lamps_photon_led.obj"), lamps + 2);
    CHECK(acf_attach::FindObj(acf, "lamps_photon_led.obj") <
          acf_attach::FindObj(acf, "GlassInterior.obj"));
    // ⚠ Moved, not duplicated — two rows naming one OBJ would draw it twice.
    int naming = 0;
    for (const auto& row : acf_attach::AttachmentRows(acf)) {
        const auto it = row.second.find(acf_attach::kFileField);
        if (it != row.second.end() &&
            fsutil::Trim(it->second) == "lamps_photon_led.obj") {
            ++naming;
        }
    }
    CHECK_EQ(naming, 1);
}

TEST("integral: an OBJ that binds our texture but is NOT drawn is left alone") {
    // ⚠ `lamps_Std.obj` is the real case: it binds `text_LIT.png` exactly as
    // `lamps.obj` does, and neither XP12 `.acf` attaches it. Twinning it would
    // add geometry to an aeroplane that was not drawing it — and gating it would
    // be a pointless edit to a payware file.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    GiveIntegralCockpit(fa);
    const fs::path std_ = fa.objects() / "lamps_Std.obj";
    Write(std_, BindingObj("text.png", "text_LIT.png"));
    const std::string before = Read(std_);

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    CHECK_EQ(Read(std_), before);
    CHECK(!Exists(fa.objects() / "lamps_Std_photon_led.obj"));
    CHECK_EQ(acf_attach::FindObj(Read(fa.folder() / "ToLissA320.acf"),
                                 "lamps_Std_photon_led.obj"), -1);
    // The drawn one still got its twin.
    CHECK(Exists(fa.objects() / "lamps_photon_led.obj"));
}

TEST("integral: one refused fixture withholds the switch everywhere") {
    // ⚠ THE TESTER'S A319, 2026-08-25. Both the placard atlas in objects/ AND
    // its backup read as already recolored (a lost manifest once backed our own
    // output up as stock), so the placard fixture refused — and the knobs
    // fixture went ahead alone: gated, twinned, attached. The plugin offers the
    // Integral row for ANY twin on disk, so the shipped result was a switch
    // that moved the knob markings while the placards inches away held still.
    // Gating is all-or-nothing across fixtures now.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    GiveIntegralCockpit(fa);
    WriteRecoloredLit(fa.objects() / "text_LIT.png", 512);
    std::error_code ec;
    fs::create_directories(fa.backupDir(), ec);
    WriteRecoloredLit(fa.backupDir() / "text_LIT.png", 512);

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    // The knobs fixture could derive — but NO fixture may be gated or twinned.
    CHECK(!Exists(fa.objects() / "lamps_photon_led.obj"));
    CHECK(!Exists(fa.objects() / "knobs_photon_led.obj"));
    CHECK(!Contains(Read(fa.objects() / "lamps.obj"),
                    "ToLissPhoton/interior/integral"));
    CHECK(!Contains(Read(fa.objects() / "knobs.obj"),
                    "ToLissPhoton/interior/integral"));
    const std::string acf = Read(fa.folder() / "ToLissA320.acf");
    CHECK_EQ(acf_attach::FindObj(acf, "lamps_photon_led.obj"), -1);
    CHECK_EQ(acf_attach::FindObj(acf, "knobs_photon_led.obj"), -1);
}

TEST("integral: a poisoned backup heals from a provably-stock objects/ copy") {
    // The backup already exists and holds OUR OUTPUT (the lost-manifest
    // poisoning above); objects/ is stock — say a ToLiss update just restored
    // it. `BackupOnce` skips (already have one) and would leave the poison in
    // place forever: this install works, but the NEXT one finds our output in
    // objects/, falls back to the poisoned backup, and refuses. The refresh is
    // what makes one clean re-sync heal the aircraft durably.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    GiveIntegralCockpit(fa);
    const std::string stockBytes = Read(fa.objects() / "text_LIT.png");
    std::error_code ec;
    fs::create_directories(fa.backupDir(), ec);
    WriteRecoloredLit(fa.backupDir() / "text_LIT.png", 512);

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    // The install went ahead in full…
    CHECK(Exists(fa.objects() / "lamps_photon_led.obj"));
    // …and the backup now holds the stock bytes objects/ carried.
    CHECK_EQ(Read(fa.backupDir() / "text_LIT.png"), stockBytes);

    // The reinstall that used to hit the refusal now has a stock source.
    actions::Install(o, gLog);
    CHECK(Exists(fa.objects() / "text_LIT_photon_led.png"));
    lit::Image led;
    std::string err;
    CHECK(image::LoadPng(fa.objects() / "text_LIT_photon_led.png", led, err));
    CHECK(lit::LooksRecolored(led, lit::Texture::kPlacards));
}

TEST("integral: a gated OBJ backup heals from an un-gated objects/ copy") {
    // The OBJ twin of the texture case above: a backup that already carries the
    // gate is not a stock file, and while objects/ holds a provably un-gated
    // copy it is the better backup.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    GiveIntegralCockpit(fa);
    const std::string stockObj = Read(fa.objects() / "lamps.obj");
    std::string gated, gerr;
    CHECK(integral::PatchText(stockObj, integral::Era::kOldHalogen, "",
                              "0.0.0", gated, gerr));
    std::error_code ec;
    fs::create_directories(fa.backupDir(), ec);
    Write(fa.backupDir() / "lamps.obj", gated);

    actions::Options o = fa.Opts("stock");
    o.interior = true;
    actions::Install(o, gLog);

    CHECK_EQ(Read(fa.backupDir() / "lamps.obj"), stockObj);
}

// ─── the BSS NEO compensation, end to end ────────────────────────────────────

TEST("interior: --neo brightens the staged cockpit OBJ above the user's setting") {
    // The compensation is a multiplier on the intensity, baked into slot 8 of
    // every light line. See core/neomod.h for why, core/patch_intensity.h for
    // how, and docs/neo_compat_plan.md for the evidence.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    Write(fa.root() / "Output" / "preferences" / kProfilesJsonName,
          "{\n  \"$cockpit\": {\"optimized\": 0, \"intensity\": 2.00}\n}\n");

    actions::Options o = fa.Opts();
    o.interior = true;
    o.neo = true;
    actions::Install(o, gLog);

    const double expected = intensity::EffectiveFactor(2.0, true);
    const std::string obj = Read(fa.objects() / kInteriorObj);
    CHECK(intensity::SameFactor(intensity::FactorIn(obj), expected));
    // and it is genuinely brighter than the setting alone
    CHECK(expected > 2.0);
    // the sentinels still survive the bigger factor
    CHECK(Contains(obj, kInteriorObjNeedle));
    CHECK(marker::Parse(obj).found);
}

TEST("interior: --neo is PERSISTED, or the plugin undoes it on the next load") {
    // ⚠ THE BUG THIS EXISTS TO PREVENT. The plugin recomputes the same product on
    // every aircraft load and rewrites the OBJ when it disagrees. If the
    // installer baked a boost the plugin could not know about, the very next load
    // would quietly patch it back out and the cockpit would go dim again some
    // time after a successful install — with nothing to connect the two events.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());

    actions::Options o = fa.Opts();
    o.interior = true;
    o.neo = true;
    actions::Install(o, gLog);

    const std::string root = fsutil::PathToUtf8(fa.root());
    CHECK(intensity::SavedNeo(root));
    // The factor the plugin would compute on load equals the one on disk.
    const double asPluginSeesIt =
        intensity::EffectiveFactor(intensity::SavedFactor(root),
                                   intensity::SavedNeo(root));
    CHECK(intensity::SameFactor(
        intensity::FactorIn(Read(fa.objects() / kInteriorObj)), asPluginSeesIt));
}

TEST("interior: a DRY RUN never writes the NEO flag to the user's preferences") {
    // ⚠ The one write in InstallInterior that lands OUTSIDE the aircraft folder,
    // and therefore the easy one to forget: nothing about a dry run on an
    // aeroplane suggests a file two directories away in Output/preferences.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());

    actions::Options o = fa.Opts();
    o.interior = true;
    o.neo = true;
    o.dryRun = true;
    actions::Install(o, gLog);

    CHECK(!intensity::SavedNeo(fsutil::PathToUtf8(fa.root())));
    CHECK(!fs::exists(fa.root() / "Output" / "preferences" / kProfilesJsonName));
}

TEST("interior: installing WITHOUT --neo clears a previously saved flag") {
    // Unticking the box has to mean something. Without this the flag would be
    // write-once and a user who removed the lighting mod could never get their
    // authored cockpit back from the installer.
    TempDir tmp;
    FakePayload pay(tmp / "payload");
    FakeAircraft fa(tmp.path());
    Write(fa.folder() / "ToLissA320.acf", StockAcf());
    const std::string root = fsutil::PathToUtf8(fa.root());
    CHECK(intensity::SaveNeo(root, true));

    actions::Options o = fa.Opts();
    o.interior = true;
    o.neo = false;
    actions::Install(o, gLog);

    CHECK(!intensity::SavedNeo(root));
    // and the OBJ is back to the authored brightness, carrying no trace
    const std::string obj = Read(fa.objects() / kInteriorObj);
    CHECK(!Contains(obj, intensity::kFactorPrefix));
    CHECK(Contains(obj, "airplane_panel_sp -0.472 1.09 -3.35 1 0.37 0.16 0 "
                        "1.414 0 0 0 1"));
}
