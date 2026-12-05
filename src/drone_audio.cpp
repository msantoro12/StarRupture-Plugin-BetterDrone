#include "drone_audio.h"
#include "drone_config.h"
#include "drone_interact.h"
#include "object_ref.h"
#include "plugin_helpers.h"
#include "drone_fields.h"
#include <Chimera_classes.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace DroneAudio
{
    namespace
    {
        constexpr float kActiveEpsilon = 0.0001f;

        // Drones are rediscovered and station components re-read on this
        // cadence. Stations themselves are not searched for here: see
        // g_stations.
        constexpr float kRescanSeconds = 0.5f;

        // The piloted drone's own components are reapplied every tick (see
        // ApplyDroneVolumes) since the cached list is always tiny -- typically
        // one drone, three components. Station components can't make the same
        // guarantee (a built-out base can have many drone stations), so they
        // stay on a timer instead of every tick, just a faster one than
        // discovery so the audible gap between writes shrinks.
        constexpr float kStationApplySeconds = 0.25f;

        std::atomic<float> g_vol[kVolCount] = { 1.0f, 1.0f, 1.0f, 1.0f };
        std::atomic<bool> g_pendingApply{ false };
        float g_rescanTimer = 0.0f;
        float g_stationApplyTimer = 0.0f;

        // Components found by the last rescan, re-read every kRescanSeconds and
        // written far more often than that (see ApplyDroneVolumes /
        // ApplyStationVolumes). A drone or station can be destroyed between
        // rescans (recall, despawn, world travel), so each entry is an
        // ObjectRef, checked on every use, never a raw pointer.
        struct CachedDrone
        {
            ObjectRef<SDK::UAudioComponent> idle;
            ObjectRef<SDK::UAudioComponent> movement;
            ObjectRef<SDK::UAudioComponent> rotation;
        };
        std::vector<CachedDrone> g_cachedDrones;
        std::vector<ObjectRef<SDK::UAudioComponent>> g_cachedStationComponents;

        // The drone stations of g_cachedWorld. Finding them means naming every
        // building in the world, so that is done once per world; the loader's
        // begin-play event then adds the ones built or streamed in later.
        std::vector<ObjectRef<SDK::ACrBuildingActorBase>> g_stations;
        bool g_beginPlayHooked = false;

        // The world the caches above were filled from. A different world
        // means a travel happened, so everything cached belongs to the old one.
        ObjectRef<SDK::UWorld> g_cachedWorld;

        void DropCaches()
        {
            g_cachedDrones.clear();
            g_cachedStationComponents.clear();
            g_stations.clear();
            g_cachedWorld.Reset();
        }

        bool IsActive()
        {
            for (int v = 0; v < kVolCount; ++v)
            {
                if (std::fabs(g_vol[v].load(std::memory_order_relaxed) - 1.0f) > kActiveEpsilon)
                    return true;
            }
            return false;
        }

        // Compare before writing.
        // SetVolumeMultiplier is not free of side effects -- re-asserting a value the
        // component already had, twice a second, was audible as a faint cycling
        // on/off artifact even with the volume at zero. Reading VolumeMultiplier back
        // and writing only on a real difference makes the steady state completely
        // silent.
        void SetComponentVolume(const ObjectRef<SDK::UAudioComponent>& ref, float volume)
        {
            SDK::UAudioComponent* audio = ref.Get();
            if (!audio) return;
            if (std::fabs(audio->VolumeMultiplier - volume) <= kActiveEpsilon) return;

            audio->SetVolumeMultiplier(volume);
        }

        bool NameHasDrone(SDK::UObject* obj)
        {
            if (!obj) return false;

            std::string name = obj->GetName();
            for (char& c : name)
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');

            return name.find("drone") != std::string::npos;
        }

        void AddStation(SDK::AActor* actor)
        {
            if (!actor || !actor->IsA(SDK::ACrBuildingActorBase::StaticClass()) || !NameHasDrone(actor))
                return;

            const ObjectRef<SDK::ACrBuildingActorBase> station(static_cast<SDK::ACrBuildingActorBase*>(actor));
            if (std::none_of(g_stations.begin(), g_stations.end(),
                [actor](const ObjectRef<SDK::ACrBuildingActorBase>& ref) { return ref.Get() == actor; }))
                g_stations.push_back(station);
        }

        // Ignored until the world's stations have been searched for once: that
        // search finds whatever began play before it.
        void OnActorBeginPlay(void* actor)
        {
            if (g_cachedWorld.Get())
                AddStation(static_cast<SDK::AActor*>(actor));
        }

        void FindStations(SDK::UWorld* world)
        {
            g_stations.clear();

            SDK::TArray<SDK::AActor*> actors{};
            SDK::UGameplayStatics::GetAllActorsOfClass(
                world, SDK::ACrBuildingActorBase::StaticClass(), &actors);

            for (int32_t i = 0; i < actors.Num(); ++i)
                AddStation(actors[i]);
        }

        // Re-discovers drones and re-reads the stations' components into the
        // caches above. Never called more than once per kRescanSeconds -- see
        // Tick().
        void RescanWorld()
        {
            SDK::UWorld* world = PluginSdkRuntime::GetWorld();
            if (!world)
            {
                DropCaches();
                return;
            }

            g_cachedDrones.clear();
            g_cachedStationComponents.clear();

            // Without the begin-play event, searching again is the only way to
            // see a new station.
            if (!g_beginPlayHooked || g_cachedWorld.Get() != world)
                FindStations(world);
            g_cachedWorld.Set(world);

            // Piloted drone audio
            {
                SDK::TArray<SDK::AActor*> actors{};
                SDK::UGameplayStatics::GetAllActorsOfClass(
                    world, SDK::ACrCharacterDroneBase::StaticClass(), &actors);

                for (int32_t i = 0; i < actors.Num(); ++i)
                {
                    auto* drone = static_cast<SDK::ACrCharacterDroneBase*>(actors[i]);
                    if (!drone) continue;

                    CachedDrone cached;
                    cached.idle.Set(DroneFields::ValueOr(DroneFields::IdleSound, drone));
                    cached.movement.Set(DroneFields::ValueOr(DroneFields::MovementSound, drone));
                    cached.rotation.Set(DroneFields::ValueOr(DroneFields::RotationSound, drone));
                    g_cachedDrones.push_back(cached);
                }
            }

            // Building drone station audio
            {
                g_stations.erase(std::remove_if(g_stations.begin(), g_stations.end(),
                                     [](const ObjectRef<SDK::ACrBuildingActorBase>& ref) { return !ref.Get(); }),
                                 g_stations.end());

                for (const ObjectRef<SDK::ACrBuildingActorBase>& station : g_stations)
                {
                    auto* soundsAt = DroneFields::StateAudioComponents.In(station.Get());
                    if (!soundsAt)
                        continue;
                    SDK::TArray<SDK::UAudioComponent*>& sounds = *soundsAt;
                    for (int32_t s = 0; s < sounds.Num(); ++s)
                    {
                        if (sounds[s])
                            g_cachedStationComponents.emplace_back(sounds[s]);
                    }
                }
            }
        }

        // Cheap: the cached list is a handful of components (typically one
        // piloted drone, three components) -- safe to walk and
        // compare-before-write every tick, which is what closes the audible
        // gap between the game re-asserting its own volume and us catching it.
        void ApplyDroneVolumes()
        {
            const float idleVol     = g_vol[kVolIdle].load(std::memory_order_relaxed);
            const float movementVol = g_vol[kVolMovement].load(std::memory_order_relaxed);
            const float rotationVol = g_vol[kVolRotation].load(std::memory_order_relaxed);

            for (const CachedDrone& cached : g_cachedDrones)
            {
                SetComponentVolume(cached.idle, idleVol);
                SetComponentVolume(cached.movement, movementVol);
                SetComponentVolume(cached.rotation, rotationVol);
            }
        }

        // Not walked every tick -- a built-out base can have many drone
        // stations, unlike the always-tiny piloted-drone list above. See
        // kStationApplySeconds.
        void ApplyStationVolumes()
        {
            const float stationVol = g_vol[kVolStation].load(std::memory_order_relaxed);

            for (const ObjectRef<SDK::UAudioComponent>& audio : g_cachedStationComponents)
                SetComponentVolume(audio, stationVol);
        }

        void ReadAudioConfig()
        {
            for (int v = 0; v < kVolCount; ++v)
                g_vol[v].store(DroneConfig::Config::ReadPanel(DroneConfig::AudioVolumeId(v)), std::memory_order_relaxed);
        }

        // The listener override this file set, so it is cleared once and only
        // on the controller that still carries it. Game thread only.
        std::atomic<bool> g_earsEnabled{ true };
        ObjectRef<SDK::APlayerController> g_earsController;
        ObjectRef<SDK::USceneComponent>   g_earsRoot;
        bool g_earsSet = false;
    }

    void Initialize()
    {
        g_rescanTimer = 0.0f;
        g_stationApplyTimer = 0.0f;
        g_pendingApply.store(false, std::memory_order_relaxed);

        ReadAudioConfig();

        auto* hooks = GetSelf()->hooks;
        if (hooks->Actors && hooks->NativePointers && hooks->NativePointers->ActorBeginPlay)
        {
            hooks->Actors->RegisterOnActorBeginPlay(OnActorBeginPlay);
            g_beginPlayHooked = hooks->NativePointers->ActorBeginPlay() != 0;
        }
        if (!g_beginPlayHooked)
            LOG_WARN("DroneAudio: no actor begin-play event, so drone stations are searched for twice a second");
    }

    void Shutdown()
    {
        if (auto* self = GetSelf(); self && self->hooks->Actors)
            self->hooks->Actors->UnregisterOnActorBeginPlay(OnActorBeginPlay);
        g_beginPlayHooked = false;

        // Plain memory only -- none of the objects behind these are touched.
        DropCaches();
    }

    void OnWorldEnd()
    {
        ReleaseBodyEars();
        DropCaches();
    }

    void ResetVolumes()
    {
        for (const CachedDrone& cached : g_cachedDrones)
        {
            SetComponentVolume(cached.idle, 1.0f);
            SetComponentVolume(cached.movement, 1.0f);
            SetComponentVolume(cached.rotation, 1.0f);
        }
        for (const ObjectRef<SDK::UAudioComponent>& audio : g_cachedStationComponents)
            SetComponentVolume(audio, 1.0f);

        // A later re-enable rescans from scratch instead of trusting these.
        DropCaches();
    }

    void ApplySavedConfig()
    {
        ReadAudioConfig();
        g_pendingApply.store(true, std::memory_order_relaxed);
    }

    void SetVolume(const char* key, float value)
    {
        if (!key) return;

        for (int v = 0; v < kVolCount; ++v)
        {
            if (strcmp(kVolumeKeys[v], key) != 0)
                continue;

            const float clamped = value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);
            g_vol[v].store(clamped, std::memory_order_relaxed);
            g_pendingApply.store(true, std::memory_order_relaxed);
            return;
        }
    }

    void Tick(float deltaSeconds)
    {
        if (g_pendingApply.exchange(false, std::memory_order_relaxed))
        {
            // A slider changed -- rescan and apply immediately rather than
            // waiting out the timers, same as before this change. Bounded to
            // however long the user is actively dragging a row.
            g_rescanTimer = 0.0f;
            g_stationApplyTimer = 0.0f;
            if (IsActive())
            {
                RescanWorld();
                ApplyDroneVolumes();
                ApplyStationVolumes();
            }
            return;
        }

        if (!IsActive())
            return;

        // A travel since the last rescan: nothing cached belongs to this
        // world, so rescan now rather than write to the old world's leftovers.
        if (g_cachedWorld.Get() != PluginSdkRuntime::GetWorld())
            g_rescanTimer = kRescanSeconds;

        g_rescanTimer += deltaSeconds;
        if (g_rescanTimer >= kRescanSeconds)
        {
            g_rescanTimer = 0.0f;
            RescanWorld();
            g_stationApplyTimer = 0.0f;
            ApplyStationVolumes();
        }

        // Every tick: the drone's own few components (see ApplyDroneVolumes).
        ApplyDroneVolumes();

        g_stationApplyTimer += deltaSeconds;
        if (g_stationApplyTimer >= kStationApplySeconds)
        {
            g_stationApplyTimer = 0.0f;
            ApplyStationVolumes();
        }
    }

    void SetBodyEarsEnabled(bool enabled)
    {
        g_earsEnabled.store(enabled, std::memory_order_relaxed);
    }

    // The engine keeps only a weak pointer to the component. If that dies
    // with the override still on, the zero offset is used as a world
    // position, so the override is always cleared explicitly.
    void ReleaseBodyEars()
    {
        if (!g_earsSet)
            return;

        // A controller that is gone took its override with it.
        if (SDK::APlayerController* controller = g_earsController.Get())
            controller->ClearAudioListenerOverride();
        LOG_INFO("DroneAudio: you hear from the game's own listener again");

        g_earsController.Reset();
        g_earsRoot.Reset();
        g_earsSet = false;
    }

    void TickBodyEars()
    {
        SDK::APlayerController* controller = LocalPlayerController();
        SDK::ACrCharacterPlayerBase* character = LocalPlayerCharacter();
        SDK::USceneComponent* root = nullptr;
        if (g_earsEnabled.load(std::memory_order_relaxed) && controller && character &&
            !DroneFields::Dead(character) && DroneFields::InDrone(character))
        {
            root = character->K2_GetRootComponent();
        }

        if (g_earsSet && (!root || g_earsController.Get() != controller || g_earsRoot.Get() != root))
            ReleaseBodyEars();

        if (!root || g_earsSet)
            return;

        controller->SetAudioListenerOverride(root, SDK::FVector{}, SDK::FRotator{});
        g_earsController.Set(controller);
        g_earsRoot.Set(root);
        g_earsSet = true;
        LOG_INFO("DroneAudio: you hear from your body while the drone is out");
    }

    void ShutdownBodyEars()
    {
        if (OnGameThread())
            ReleaseBodyEars();
        else if (g_earsSet)
            LOG_WARN("DroneAudio: shut down off the game thread while you hear from your body; that stays until you leave the world");

        g_earsController.Reset();
        g_earsRoot.Reset();
        g_earsSet = false;
    }
}
