#pragma once
// Our side of NR Control (the OptiScaler route's menu, drawn by this DLL over the game's swap chain: nr_pe_menu.cpp),
// through the page nr_control_shared.hpp lays out: what NR is doing, for the menu to show, and the game window's
// keyboard and mouse for it, kept from the game while the menu is open.
#include "nr_ini_network.hpp"
#include <cstdint>
#include <string>
#include <vector>

// A text the menus show as it comes and translate there (nr_lang.hpp tr_text): make_lang.py takes the literal into
// the language file.
#ifndef NR_N
#define NR_N(text) text
#endif

namespace nr::control { struct Shared; }

namespace nr::pe::control {

struct Status {
    uint32_t route = 1;             // 1 OptiScaler D3D12, 2 OptiScaler Vulkan
    bool renodx = false, nr_on = true, preprocess = false, building = false;
    float gpu_ms = 0.f, network_ms = 0.f;
    uint32_t width = 0, height = 0, nr_width = 0, nr_height = 0, passes = 1;
    uint32_t render_width = 0, render_height = 0;   // the game's render extent (the depth guide's), 0 unknown
    uint32_t placement = 0;         // 0 not known, 1 after the upscaler, 2 before it (OptiScaler's frame info)
    uint32_t output_width = 0, output_height = 0;   // the upscaler's output (the game's DLSS evaluate), 0 unknown
    int net_running = -1, net_want = -1;   // nr::NetworkChoice, -1 none / not known
    std::string net_why[nr::kNetworkChoices];              // why each network cannot run in this run ("" it can)
    int building_net = -1;                 // the network being built, -1 none
    float build_progress = 0.f;            // 0..1 (nr_pe_session.hpp build_progress)
    std::string build_phase;               // its stage in words
    std::vector<std::string> panel;        // the engine-data panel's lines (nr_engine_panel.hpp)
    int layer = 0;                         // the .asi's NR-chain layer this run was (its row), 0 none
    float fast_passes = 0.f;
    bool motion = false, fast_fallback = false;
    uint8_t il_missing = 0;                // Passes (fast) Interleaved chosen and not run: why (nr::control::il_missing_note)
    bool spatial_missing = false;          // a wilsjo2 layer's peripheral compression could not run (kSpatialMissingNote)
    bool fast_fallback_spatial = false;    // Feedback / Hybrid not run because of peripheral compression
    uint32_t reuse = 0;                    // frame reuse: as nr::control::LayerStatus::reuse
    float reuse_share = -1.f;
    std::string reuse_note;
    bool waiting = false;                  // the run passed its frame through, not building (`waiting_why`)
    bool ran = false;                      // this run's network ran (a switch builds behind the network before)
    std::string waiting_why;
    int aco = 0;                           // ACO Mode in this run (Session::State::aco), its reason, RDNA3's code
    std::string aco_why;
    bool aco_rdna3 = false;
    int device_path = 0;                   // the device the network runs on (Session::State::device_path)
    bool vram_known = false;               // the process's device-local heap: use, budget, size (Session::video_memory)
    uint64_t vram_usage = 0, vram_budget = 0, vram_heap = 0;
};
// From each evaluate; written about four times a second. The first call starts the input watcher.
void report(const Status& s);
// The input watcher (End, the menu's keys and mouse) started without waiting for NR's first evaluate: NR Control drawn
// by this DLL calls it once it is installed, so the menu opens while no layer runs (all off, a game still in its menus).
void start_input();
// The window of the swap chain NR Control is drawn on (its OutputWindow): the window its input is read from. Until the
// menu names one, the largest visible window of the process (a game's launch splash can be that: End was never read).
void menu_window(void* window);   // (an HWND)
// The page (never null).
nr::control::Shared* page();
// The .asi's NR chain, for NR Control's status: the layers there are now (rows of others are emptied), and one layer's
// row at a run - what ran where, or why it did not (`state` as nr::control::LayerStatus, `note` the reason).
void chain_layers(const std::vector<int>& numbers);
void layer_ran(int number, uint32_t processing, uint32_t placement, uint32_t state, const char* note);
// Prepare a layer's row before running it without clobbering its last completed state; returns its report sequence.
uint64_t layer_begin(int number, uint32_t processing, uint32_t placement);
// If report() did not update this layer after layer_begin(), mark it as not running with `note`.
void layer_end_unrecorded(int number, uint32_t processing, uint32_t placement, uint64_t seq_before, const char* note);
// Keep a layer's prior running state across an evaluation pass that intentionally skipped re-recording it.
void layer_keep(int number, uint32_t placement);
// A layer's setup changed (processing, placement, network): its row's readings (sizes, passes, network, costs, engine
// data) go until it runs as it is now.
void layer_reuse_group(int number,bool ready,float share,const char* reason);
void layer_reuse_waiting(int number, const char* reason);
void layer_reuse_failed(int number, const char* reason);
void layer_changed(int number);
// Before/after rows belong to upscaler evaluations. One evaluation can
// span several Presents or finish without an observable game Present.
struct LayerEvaluation {
    LayerEvaluation();
    ~LayerEvaluation();
    LayerEvaluation(const LayerEvaluation&) = delete;
    LayerEvaluation& operator=(const LayerEvaluation&) = delete;
};
// Present-placement rows belong to Present-layer evaluations (at Present or at DLSS-G's evaluate),
// tracked independently from upscaler evaluations so generated frames and async Presents keep their status.
struct PresentEvaluation {
    PresentEvaluation();
    ~PresentEvaluation();
    PresentEvaluation(const PresentEvaluation&) = delete;
    PresentEvaluation& operator=(const PresentEvaluation&) = delete;
};
void present_layers(); // clear running rows with no recording since the preceding presentation
// The .asi's build and its frame-generation line, for NR Control (and its report).
void asi_facts(const char* build, const char* frame_gen);
// Route-level status/error line shown when no route is active (Shared::state).
void route_state(const char* text);
// HUD FIX's line for NR Control: what it does now (null: unchanged) and why Mode 2 / 3 / 4 cannot run (null: unchanged,
// "" it can).
void hud_facts(const char* now, const char* why_game, const char* why_captured, const char* why_estimated);
// Anti-Latency and even frame pacing for NR Control (nr::control::Shared al_state ... pace_presents)
void latency_facts(uint32_t al_state, float period_ms, float latency_ms, uint32_t pace_state, float hold_ms, float hold_frames,
                   uint32_t presents_per_frame);

}  // namespace nr::pe::control
