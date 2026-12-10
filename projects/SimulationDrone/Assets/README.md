# SimulationDrone assets

A quadrotor racing a gate course, flown by a controller written in Lua.

Generate the assets after a fresh clone (they are not tracked):

```
python3 projects/SimulationDrone/Tools/generate_drone_scene.py
```

Then open the project in the editor and press Play.

Or fly it with no window at all, as fast as the CPU allows:

```
bin/Release-linux-x64/UHE_SERVER -project projects/SimulationDrone -seconds 60
```

The lap times appear in the log; the same run always ends with the same
state hash.

## What happens

The drone takes off from its pad, then flies through eight gates in order,
lap after lap. `Scripts/Autopilot.lua` only sets the four motor thrusts; the
physics engine works out the motion, so a too-sharp turn really does swing
wide and a motor that saturates really does cost height.

- **M**, or the button at the bottom right, switches between the autopilot
  and manual flight.
- Manual: **W/S** forward and back, **A/D** sideways, **Q/E** turn,
  **Space/Ctrl** climb and descend. The sticks command a velocity, so the
  drone levels out when you let go.
- The HUD shows the next gate, lap and best lap times, speed, the height
  over the ground (a downward ray), the nearest obstacle seen by a
  16-beam LiDAR ring, and the four motor outputs.
- The cyan beacon hangs over the gate the autopilot is heading for.

## Files

| File | What it is |
|---|---|
| `Scenes/GateRun.unhuman` | The course, the drone, the camera and the HUD |
| `Scripts/Autopilot.lua` | Flight controller, motor mixer, sensors and HUD readouts |
| `Scripts/ChaseCamera.lua` | The camera that follows the drone |
| `Models/*.gltf` | Simple solid-colour meshes the scene is built from |

The sources live in `Tools/`: change the `COURSE` list in
`generate_drone_scene.py`, or the scripts in `Tools/scripts/`, and run the
generator again. It overwrites everything here.
