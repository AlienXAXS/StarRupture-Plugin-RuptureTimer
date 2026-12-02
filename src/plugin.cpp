#include "plugin.h"
#include "plugin_helpers.h"
#include "config/plugin_config.h"
#include "net/wave_net.h"
#include "net/wave_packet.h"
#include "ui/overlay_widget.h"
#include "ui/diagnostics_window.h"
#include "debug/object_dumper.h"
#include "debug/wave_actions.h"
#include "wave/wave_fields.h"

#include "Engine_classes.hpp"

#include <cstring>
#include <string>

using namespace RuptureTimer;

static IPluginSelf* g_self = nullptr;

IPluginSelf* GetSelf() { return g_self; }

#ifndef MODLOADER_BUILD_TAG
#define MODLOADER_BUILD_TAG "dev"
#endif

// The loader refuses to load a DLL whose target doesn't match its own build.
#if defined(MODLOADER_SERVER_BUILD)
#define PLUGIN_TARGET_THIS PLUGIN_TARGET_SERVER
static const char* kBuildFlavour = "server";
#else
#define PLUGIN_TARGET_THIS PLUGIN_TARGET_CLIENT
static const char* kBuildFlavour = "client";
#endif

// The name is also the network routing key — the client and server builds must
// agree on it exactly or packets are silently dropped.
static PluginInfo s_pluginInfo = {
	"AxRuptureTimer",
	MODLOADER_BUILD_TAG,
	"AlienX",
	"Shows the current Rupture Wave state, the time until the next state, and what comes next.",
	PLUGIN_DECLARED_INTERFACE,
	PLUGIN_TARGET_THIS,
	PLUGIN_GAME_BUILT_CL,
	PLUGIN_MAP_MIGRATED | PLUGIN_HANDLES_HOST_DENY
};

// Wire id = the packet schema constant, so the two cannot drift apart: bump
// kSchemaVersion in net/wave_packet.h when the packet layout changes and the
// wire id follows. "0.11.0" is the released build, which declares nothing.
static_assert(RuptureTimer::kSchemaVersion != 0, "wire id 0 means 'no wire id'");
static const PluginWireInfo s_wireInfo = { RuptureTimer::kSchemaVersion, "0.11.0" };

static bool g_isActive       = false;
static bool g_tickRegistered = false;

// What PluginInit actually registered, so PluginShutdown undoes exactly that
// whatever the server has since done to the feature flag.
static bool g_initRan = false;

// The state of the timer feature the overlay, keys and network wiring were last
// set up for. OnTick compares it with the live flag to act on each flip.
static bool g_featureLive = false;
static char g_boundOverlayKey[32] = "";

static void BindKeys();
static void UnbindKeys();

// The server can turn the timer off and back on while the game runs. Off: take
// every window and key down and drop the session, so nothing draws and nothing
// is sent. On: bring back what the current settings ask for. Game thread.
static void SyncFeature()
{
	const bool on = RuptureTimer::Fields::WaveTimer.On();
	if (on == g_featureLive) return;
	g_featureLive = on;

	if (!on)
	{
		LOG_INFO("The rupture timer was turned off");
		UnbindKeys();
		Overlay::Unregister();
		DiagnosticsWindow::Unregister();
		WaveActions::Request(WaveActions::Action::None);
		WaveNet::ResetSession();
		return;
	}

	LOG_INFO("The rupture timer is back on");
	WaveActions::Request(WaveActions::Action::None);
	BindKeys();
	DiagnosticsWindow::ApplySettings();
	if (g_isActive) Overlay::ApplySettings();
}

static void OnTick(float deltaSeconds)
{
	SyncFeature();
	if (!g_isActive || !RuptureTimer::Fields::WaveTimer.On()) return;
	WaveNet::Tick(deltaSeconds);

	// Game thread: walking GObjects and reading UObject reflection cannot be
	// done from the render thread where the button lives.
	ObjectDumper::PumpPendingDump();
	WaveActions::PumpPendingAction();
}

static void OnOverlayKey(EModKey, EModKeyEvent) { Overlay::Toggle(); }

// Rebinds only when the configured combo actually changed, so a config edit to
// an unrelated key doesn't churn the registry.
static void BindKeys()
{
	if (!RuptureTimer::Fields::WaveTimer.On()) return;

	auto* hooks = GetHooks();
	if (!hooks || !hooks->Input) return;

	const char* wanted = Config::Get().toggleKey;
	if (!wanted || !wanted[0]) return;
	if (g_boundOverlayKey[0] && strcmp(g_boundOverlayKey, wanted) == 0) return;

	if (g_boundOverlayKey[0])
		hooks->Input->UnregisterKeybindByName(g_boundOverlayKey, EModKeyEvent::Pressed, &OnOverlayKey);

	hooks->Input->RegisterKeybindByName(wanted, EModKeyEvent::Pressed, &OnOverlayKey);
	strncpy_s(g_boundOverlayKey, sizeof(g_boundOverlayKey), wanted, _TRUNCATE);
	LOG_DEBUG("Overlay toggle bound to '%s'", g_boundOverlayKey);
}

static void UnbindKeys()
{
	auto* hooks = GetHooks();
	if (hooks && hooks->Input && g_boundOverlayKey[0])
		hooks->Input->UnregisterKeybindByName(g_boundOverlayKey, EModKeyEvent::Pressed, &OnOverlayKey);
	g_boundOverlayKey[0] = '\0';
}

static void OnConfigChanged(const char* section, const char* key, const char* newValue)
{
	// The reported value has to be passed through: the ModLoader notifies live
	// but flushes to disk separately, so re-reading the INI here would pick up
	// the previous value and leave the UI an edit behind.
	Config::Reload(section, key, newValue);
	LOG_DEBUG("Config changed: [%s] %s = %s", section ? section : "?", key ? key : "?",
		newValue ? newValue : "?");

	BindKeys();
	// The overlay only exists while a session does; outside one there is nothing
	// to re-apply it to.
	if (g_isActive) Overlay::ApplySettings();
	DiagnosticsWindow::ApplySettings();
}

static void Activate()
{
	if (g_isActive) return;

	WaveNet::ResetSession();

	Overlay::ApplySettings();
	BindKeys();

	g_isActive = true;
	LOG_INFO(RuptureTimer::Fields::WaveTimer.On() ? "RuptureTimer active" : "RuptureTimer active (timer off)");
}

static void Deactivate()
{
	if (!g_isActive) return;
	g_isActive = false;

	// Leaving the world means there is nothing to report — take the overlay down
	// rather than leaving a "Detecting session..." card on the main menu.
	Overlay::Unregister();
	WaveNet::ResetSession();
	LOG_INFO("RuptureTimer inactive");
}

static void OnWorldBeginPlay(SDK::UWorld* world, const char* worldName)
{
	LOG_DEBUG("OnWorldBeginPlay: world=%p name=%s", world, worldName ? worldName : "(null)");
	if (worldName && strcmp(worldName, "ChimeraMain") == 0)
		Activate();
}

static void OnWorldEndPlay(SDK::UWorld* world, const char* worldName)
{
	LOG_DEBUG("OnWorldEndPlay: world=%p name=%s", world, worldName ? worldName : "(null)");
	Deactivate();
}

#if !defined(MODLOADER_SERVER_BUILD)
// Hot-reload: the world began before we registered for it. The loader calls this
// on the first tick after we register if ChimeraMain is already running.
static void OnUIStateChanged(uint64_t /*oldState*/, uint64_t newState, void* /*userData*/)
{
	if ((newState & PLUGIN_UI_IN_GAMEPLAY) && !g_isActive)
	{
		LOG_INFO("ChimeraMain already running — activating now");
		Activate();
	}
}
#endif

extern "C" {

	__declspec(dllexport) PluginInfo* GetPluginInfo()
	{
		return &s_pluginInfo;
	}

	__declspec(dllexport) const PluginWireInfo* GetPluginWireInfo()
	{
		return &s_wireInfo;
	}

	// Runs after GetPluginInfo and before PluginInit, and is the only context in
	// which the loader accepts a field request. Resolve here, read from PluginInit.
	__declspec(dllexport) void OnPluginLoadHooks(IPluginSelf* self, IPluginHookScanner* scanner)
	{
		RuptureTimer::Fields::DeclareFeatures(self, scanner);
		RuptureTimer::Fields::Resolve(self, scanner);
	}

	__declspec(dllexport) bool PluginInit(IPluginSelf* self)
	{
		// First, before any early return: off its game build the loader refuses a
		// plugin whose PluginInit did not take the globals.
		PluginSdkRuntime::Init(self->hooks);

		try
		{
			g_self = self;

			LOG_INFO("RuptureTimer %s initializing (%s build)", self->version, kBuildFlavour);

			Config::Initialize(self);

			if (!Config::Get().enabled)
			{
				LOG_WARN("Plugin is disabled in config file");
				return true;
			}

			// The server can only take a feature away, never give one back, so a
			// build that lacks a value stays off for good. A server turn-off can be
			// lifted, and the plugin cannot tell the two apart here, so everything
			// below is registered either way and idles while the timer is off.
			g_featureLive = RuptureTimer::Fields::WaveTimer.On();
			if (!g_featureLive)
				LOG_WARN("The rupture timer is off: the game update moved something it reads, the server turned it off, or (dedicated server) Mod Loader is older than v1.27.0");

			auto* hooks = self->hooks;
			if (!hooks || !hooks->World)
			{
				LOG_ERROR("World hooks unavailable — cannot track the wave");
				return false;
			}

			WaveNet::Initialize();
			g_initRan = true;

			// The tick watches for the server turning the timer off or on, so it
			// runs from here and not only while a world is up.
			if (hooks->Engine && !g_tickRegistered)
			{
				hooks->Engine->RegisterOnTick(&OnTick);
				g_tickRegistered = true;
			}

			hooks->World->RegisterOnAnyWorldBeginPlay(&OnWorldBeginPlay);
			hooks->World->RegisterOnBeforeWorldEndPlay(&OnWorldEndPlay);

			// Nothing is hooked for joining players here: a snapshot sent at
			// player-join is dropped, because the client has not reported itself
			// to the loader yet. WaveNet drives that off the client-ready
			// callback instead, which fires once that is actually true.

			if (hooks->UI)
				hooks->UI->RegisterOnConfigChanged(self, &OnConfigChanged);

			// Registered up front (hidden by default) so the toggle key works
			// before a world exists — unlike the overlay, which is session-bound.
			DiagnosticsWindow::ApplySettings();
			BindKeys();

			// Hot-reload: the world may already be up. The UI state is a client
			// interface (hooks->GameMenu is null on a server), so a dedicated
			// server still asks the world for its name.
#if defined(MODLOADER_SERVER_BUILD)
			if (SDK::UWorld* currentWorld = PluginSdkRuntime::GetWorld())
			{
				const std::string worldName = currentWorld->GetName();
				if (worldName == "ChimeraMain")
				{
					LOG_INFO("ChimeraMain already running — activating now");
					Activate();
				}
			}
#else
			if (hooks->GameMenu)
				hooks->GameMenu->RegisterOnUIStateChanged(PLUGIN_UI_IN_GAMEPLAY, &OnUIStateChanged, nullptr);
#endif

			LOG_INFO("RuptureTimer initialized");
			return true;
		}
		catch (const std::exception& e)
		{
			LOG_ERROR("PluginInit: caught exception: %s", e.what());
			return false;
		}
		catch (...)
		{
			LOG_ERROR("PluginInit: caught unknown exception");
			return false;
		}
	}

	__declspec(dllexport) void PluginShutdown()
	{
		LOG_INFO("RuptureTimer shutting down...");

		g_isActive = false;

		// Only what PluginInit registered, not what the feature flag says now.
		if (g_self && g_self->hooks && g_initRan)
		{
			auto* hooks = g_self->hooks;

			if (hooks->Engine && g_tickRegistered)
			{
				hooks->Engine->UnregisterOnTick(&OnTick);
				g_tickRegistered = false;
			}
			if (hooks->World)
			{
				hooks->World->UnregisterOnAnyWorldBeginPlay(&OnWorldBeginPlay);
				hooks->World->UnregisterOnBeforeWorldEndPlay(&OnWorldEndPlay);
			}
			if (hooks->UI)
				hooks->UI->UnregisterOnConfigChanged(g_self, &OnConfigChanged);
#if !defined(MODLOADER_SERVER_BUILD)
			if (hooks->GameMenu)
				hooks->GameMenu->UnregisterOnUIStateChanged(&OnUIStateChanged, nullptr);
#endif
		}

		UnbindKeys();
		DiagnosticsWindow::Unregister();
		Overlay::Unregister();
		WaveNet::Shutdown();

		g_initRan = false;
		g_self = nullptr;
	}

} // extern "C"
