#pragma once
#include <cstdint>

// Render-time interpolation of entities and the camera (GTA SA 1.0 US).
// The game simulates at a fixed rate (see LogicHz); between two simulation ticks we show a blend of
// the previous and the current state so that 120+ FPS looks smooth.
namespace Interp {
// Microsecond accumulators for profiling (read and reset by the telemetry every second).
struct Timing {
    double restoreUs, updateUs, processUs, onTickUs, applyEntUs, applyCamUs, constructUs;
    int ticks, frames;
};
extern Timing g_timing;
double NowUs();
// A pool of the game holds more entities than the blend tables (a limit adjuster): those beyond are not blended.
bool PoolOverflow();
bool LargerPools(int& peds, int& vehicles, int& objects);   // true: a limit adjuster raised them

void SetVehicleParts(bool on);      // blend vehicle child frames (wheels, doors, forks)
bool VehicleParts();
void SetPedSkeleton(bool on);       // blend ped skeletons
bool PedSkeleton();
void SetCutsceneSkeleton(bool on);  // blend cutscene characters and the parts of cutscene objects
bool CutsceneSkeleton();

// After CGame::Process on a simulation tick: remember the new world state.
void OnTick();
// Before the render list is built: show the blended state of peds/vehicles/objects.
void ApplyEntities(float alpha);
// Show the blended camera. tickFrame = a simulation tick ran this frame (the new camera is read once per tick).
void ApplyCamera(bool tickFrame, float alpha);
// Right before CRenderer::PreRender: remember each ped's frame (ApplyHierarchies anchors the skeleton to it).
void CapturePedFrames(bool tickFrame);
// After PreRender, before the ped shadows and the scene are drawn: blend skeletons and vehicle/cutscene parts.
void ApplyHierarchies(bool tickFrame, float alpha);
// After PreRender: put back the frame of each boat, which it moves (see PutBoatsBack in interp.cpp).
void PutBoatsBack();
// Around CRenderer::PreRender on render-only frames: keep the vehicles' and peds' physics state untouched.
void SaveVehicles();
void SavePeds();
void RestorePeds();
void RestoreVehicles();
// Before the next simulation tick: put the real (latest) state back.
void Restore();
// Menu open (a save may be loaded): forget every entity, skeleton and part kept for the blend.
void Reset();
bool CameraCut();   // the last tick moved the camera to another shot
// The camera is not blended any more (or is again): nothing kept from before.
void ForgetCamera();
void NoteShownByCamera(uintptr_t ent);   // the camera turned this ped: not another mod
bool RealVehicleMatrix(uintptr_t veh, uint8_t* cmat);   // the same for a vehicle: its CMatrix put as the last tick left it
bool RealPosition(uintptr_t ped, float* pos);   // where the last tick left this ped (not the blended place shown)
void KeepShownSkeletons();   // before the tick: the skeletons of the player and of his locked target as last shown
void ShowKeptSkeletons(bool on);   // put them in / out, around the camera of the tick frame
}
