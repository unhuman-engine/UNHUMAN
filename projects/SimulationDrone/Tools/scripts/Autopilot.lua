-- Quadrotor flight controller for the Drone entity.
--
-- The drone is one rigid body. Every physics tick this script works out how
-- hard each of the four motors should push, then hands the sum of their
-- thrusts and torques to the physics engine with ApplyForce and ApplyTorque.
-- Nothing is teleported: if the motors cannot deliver what the controller
-- asks for, the drone flies worse, exactly as a real one would.
--
--   position or velocity goal -> tilt and collective thrust -> body torques
--   -> motor mixer (clamped to what a motor can do, with spin-up lag)
--
-- Two modes, switched with the Mode button or the M key:
--   Autopilot  flies the gate course in order, lap after lap
--   Manual     W/S forward and back, A/D sideways, Q/E turn,
--              Space/Ctrl climb and descend (velocity commands, so it stays level)

local GRAVITY = 9.81
local MASS = 1.0                                       -- kg, matches the rigid body
local INERTIA = { x = 0.0173, y = 0.0323, z = 0.0173 } -- box of 0.44 x 0.12 x 0.44 m
local ARM = 0.32                                       -- motor offset from the centre along x and z, m
local MOTOR_MAX = 6.0                                  -- N per motor: 2.4x the drone's weight in total
local MOTOR_LAG = 0.04                                 -- s, how long a motor takes to spin up
local YAW_PER_NEWTON = 0.02                            -- reaction torque of a propeller, N m per N of thrust

-- Motor layout in the body frame (forward is -z): position and spin direction.
local MOTORS = {
    { x = ARM,  z = -ARM, spin = 1 },  -- 1 front right
    { x = -ARM, z = ARM,  spin = 1 },  -- 2 rear left
    { x = -ARM, z = -ARM, spin = -1 }, -- 3 front left
    { x = ARM,  z = ARM,  spin = -1 }, -- 4 rear right
}

local CRUISE_SPEED = 7.5 -- m/s through the course
local GATE_RADIUS = 1.4  -- how close to the centre counts as through a gate, m

local KEY = { W = 87, A = 65, S = 83, D = 68, Q = 81, E = 69, M = 77, SPACE = 32, CTRL = 341 }

-- ── small vector helpers (the engine's Vec3 is read-only) ──────────────────

local function vec(x, y, z) return { x = x, y = y, z = z } end
local function add(a, b) return vec(a.x + b.x, a.y + b.y, a.z + b.z) end
local function sub(a, b) return vec(a.x - b.x, a.y - b.y, a.z - b.z) end
local function scale(a, s) return vec(a.x * s, a.y * s, a.z * s) end
local function dot(a, b) return a.x * b.x + a.y * b.y + a.z * b.z end
local function cross(a, b) return vec(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x) end
local function length(a) return math.sqrt(dot(a, a)) end
local function normalize(a)
    local l = length(a)
    if l < 1e-6 then return vec(0, 0, 0) end
    return scale(a, 1 / l)
end
local function clamp(v, lo, hi) return math.max(lo, math.min(hi, v)) end

-- The body's axes in world space from the transform's Euler angles. The
-- engine composes them as Rz * Ry * Rx, and the columns of that matrix are
-- the body's right, up and back directions.
local function basis(e)
    local cx, sx = math.cos(e.x), math.sin(e.x)
    local cy, sy = math.cos(e.y), math.sin(e.y)
    local cz, sz = math.cos(e.z), math.sin(e.z)
    local right = vec(cz * cy, sz * cy, -sy)
    local up = vec(cz * sy * sx - sz * cx, sz * sy * sx + cz * cx, cy * sx)
    local back = vec(cz * sy * cx + sz * sx, sz * sy * cx - cz * sx, cy * cx)
    return right, up, back
end

-- Signed angle that turns heading a into heading b about world up.
local function heading_error(a, b)
    return math.atan(a.z * b.x - a.x * b.z, a.x * b.x + a.z * b.z)
end

local function yaw_of(forward)
    return math.atan(-forward.x, -forward.z)
end

-- ── the course ──────────────────────────────────────────────────────────────

-- Gate N is the entity "Gate N"; its back axis is the way through it.
local function load_gates()
    local gates = {}
    local i = 1
    while true do
        local gate = Find("Gate " .. i)
        if not gate then break end
        local p = gate:GetPosition()
        local _, _, back = basis(gate:GetRotation())
        gates[#gates + 1] = { center = vec(p.x, p.y, p.z), through = back }
        i = i + 1
    end
    return gates
end

-- Where to aim for a gate: line up on its axis from a distance, then aim past
-- the centre so the drone carries straight through. A drone that went by on
-- the wrong side swings back round to the approach side first.
local function aim_point(gate, p)
    local ahead = dot(sub(gate.center, p), gate.through)
    if ahead > 3 then
        return sub(gate.center, scale(gate.through, math.min(ahead * 0.45, 5)))
    elseif ahead > -1.5 then
        return add(gate.center, scale(gate.through, 3))
    end
    return sub(gate.center, scale(gate.through, 7))
end

-- ── input ───────────────────────────────────────────────────────────────────

local function key_axis(positive, negative)
    local value = 0
    if Input.IsKeyPressed(positive) then value = value + 1 end
    if Input.IsKeyPressed(negative) then value = value - 1 end
    return value
end

local function read_mode(self)
    local key = Input.IsKeyPressed(KEY.M)
    if key and not self.mode_key_down then self.manual = not self.manual end
    self.mode_key_down = key
    local clicks = self.hud.button and self.hud.button:GetClicks() or 0
    if clicks ~= self.mode_clicks then
        self.mode_clicks = clicks
        self.manual = not self.manual
    end
end

-- ── guidance: what velocity and heading the drone should have now ─────────

local function finish_gate(self)
    self.next_gate = self.next_gate + 1
    if self.next_gate <= #self.gates then return end
    local time = self.lap_time
    if not self.best_lap or time < self.best_lap then self.best_lap = time end
    Log.info(string.format("Lap %d: %.2f s (best %.2f s)", self.lap, time, self.best_lap))
    self.lap = self.lap + 1
    self.lap_time = 0
    self.next_gate = 1
end

local function guidance(self, p, v, forward, dt)
    if self.manual then
        self.heading = self.heading - 1.6 * key_axis(KEY.E, KEY.Q) * dt
        local face = vec(-math.sin(self.heading), 0, -math.cos(self.heading))
        local right = vec(-face.z, 0, face.x)
        local goal = add(add(scale(face, 8 * key_axis(KEY.W, KEY.S)), scale(right, 6 * key_axis(KEY.D, KEY.A))),
                         vec(0, 3 * key_axis(KEY.SPACE, KEY.CTRL), 0))
        return goal, face
    end

    -- Climb clear of the pad before heading for the first gate.
    if not self.airborne then
        if p.y > 2.5 then self.airborne = true end
        return vec(0, 2.5, 0), forward
    end

    local gate = self.gates[self.next_gate]
    local to_center = sub(gate.center, p)
    local ahead = dot(to_center, gate.through)
    local miss = length(sub(to_center, scale(gate.through, ahead)))
    if ahead < 0 and ahead > -1.5 and miss < GATE_RADIUS then
        finish_gate(self)
        gate = self.gates[self.next_gate]
    end

    local goal = scale(normalize(sub(aim_point(gate, p), p)), CRUISE_SPEED)
    local face = vec(v.x, 0, v.z)
    if length(face) < 1 then face = vec(gate.through.x, 0, gate.through.z) end
    return goal, normalize(face)
end

-- ── control ─────────────────────────────────────────────────────────────────

-- Splits a collective thrust and a body torque over the four motors. A motor
-- pushes between zero and MOTOR_MAX; whatever does not fit is lost.
local function mix(thrust, torque)
    local commands = {}
    for i, m in ipairs(MOTORS) do
        local share = thrust / 4
            + torque.x * (-m.z) / (4 * ARM * ARM)
            + torque.z * m.x / (4 * ARM * ARM)
            + torque.y * m.spin / (4 * YAW_PER_NEWTON)
        commands[i] = clamp(share, 0, MOTOR_MAX)
    end
    return commands
end

-- ── sensors ─────────────────────────────────────────────────────────────────

-- Raycast takes a direction in the drone's own frame.
local function sense(self, right, up, back)
    -- Altimeter: straight down in the world, whatever the tilt.
    local down = vec(0, -1, 0)
    self.altitude = self:Raycast(dot(down, right), dot(down, up), dot(down, back), 60)

    -- A 16-beam LiDAR ring in the body's plane.
    local nearest = nil
    for i = 0, 15 do
        local angle = i * math.pi / 8
        local range = self:Raycast(math.cos(angle), 0, math.sin(angle), 25)
        if range and (not nearest or range < nearest) then nearest = range end
    end
    self.nearest = nearest
end

-- ── what you see ────────────────────────────────────────────────────────────

local function animate(self, dt, armed)
    for i = 1, 4 do
        local rotor = self.rotors[i]
        if rotor then
            -- A speed the eye can follow: the real 10 000 rpm would strobe at 60 frames a second.
            local speed = (armed and 18 or 0) + 30 * self.thrust[i] / MOTOR_MAX
            self.rotor_angle[i] = (self.rotor_angle[i] + MOTORS[i].spin * speed * dt) % (2 * math.pi)
            rotor:SetRotation(0, self.rotor_angle[i], 0)
        end
    end
    if self.marker and #self.gates > 0 then
        local c = self.gates[self.next_gate].center
        self.marker:SetPosition(c.x, c.y + 2.3 + 0.15 * math.sin(self.ticks * 0.02), c.z)
        self.marker:SetRotation(0.785, self.ticks * 0.012, 0)
    end
end

local function set_text(entity, text)
    if entity then entity:SetText(text) end
end

local function show(self, v)
    local hud = self.hud
    set_text(hud.mode, self.manual and "MANUAL" or "AUTOPILOT")
    if hud.mode then
        if self.manual then hud.mode:SetColor(1.0, 0.75, 0.3) else hud.mode:SetColor(0.45, 0.9, 1.0) end
    end
    set_text(hud.button, self.manual and "Autopilot  (M)" or "Fly manually  (M)")
    set_text(hud.gate, string.format("Gate %d / %d", self.next_gate, #self.gates))
    local best = self.best_lap and string.format("   best %.1f s", self.best_lap) or ""
    set_text(hud.lap, string.format("Lap %d   %.1f s%s", self.lap, self.lap_time, best))
    set_text(hud.speed, string.format("Speed  %.1f m/s", length(v)))
    set_text(hud.altitude, self.altitude and string.format("Altitude  %.1f m", self.altitude) or "Altitude  --")
    set_text(hud.lidar, self.nearest and string.format("LiDAR nearest  %.1f m", self.nearest) or "LiDAR  clear")
    for i = 1, 4 do
        if hud.motors[i] then hud.motors[i]:SetValue(self.thrust[i] / MOTOR_MAX) end
    end
end

-- ── lifecycle ───────────────────────────────────────────────────────────────

function OnCreate(self)
    self.gates = load_gates()
    self.next_gate = 1
    self.lap = 1
    self.lap_time = 0
    self.best_lap = nil
    self.airborne = false
    self.armed_for = 0
    self.thrust = { 0, 0, 0, 0 }
    self.rotor_angle = { 0, 0.8, 1.6, 2.4 }
    self.heading = 0
    self.manual = false
    self.mode_key_down = false
    self.mode_clicks = 0
    self.ticks = 0

    self.rotors = {}
    for i = 1, 4 do self.rotors[i] = Find("Rotor " .. i) end
    self.marker = Find("Next Gate Marker")
    self.hud = {
        mode = Find("HUD Mode"),
        gate = Find("HUD Gate"),
        lap = Find("HUD Lap"),
        speed = Find("HUD Speed"),
        altitude = Find("HUD Altitude"),
        lidar = Find("HUD Lidar"),
        button = Find("Mode Button"),
        motors = {},
    }
    for i = 1, 4 do self.hud.motors[i] = Find("HUD Motor " .. i) end
    if #self.gates == 0 then
        Log.warn("Autopilot: no entities named 'Gate 1', 'Gate 2', ... to fly through; starting in manual")
        self.manual = true
    else
        Log.info(string.format("Autopilot: %d gates on the course", #self.gates))
    end
end

function OnUpdate(self, dt)
    self.ticks = self.ticks + 1
    read_mode(self)
    if #self.gates == 0 then self.manual = true end

    local p = self:GetPosition()
    local v = self:GetLinearVelocity()
    local w = self:GetAngularVelocity()
    local right, up, back = basis(self:GetRotation())
    local forward = vec(-back.x, 0, -back.z)
    if length(forward) < 1e-3 then forward = vec(0, 0, -1) end
    forward = normalize(forward)
    -- Manual mode holds the heading the drone had when it took over.
    if not self.manual then self.heading = yaw_of(forward) end

    -- The motors idle for a second before anything moves.
    self.armed_for = self.armed_for + dt
    local armed = self.armed_for > 1.0

    -- Velocity loop: the acceleration wanted, limited to a sane tilt.
    local goal_velocity, goal_heading = guidance(self, p, v, forward, dt)
    local accel = scale(sub(goal_velocity, v), 2.6)
    local horizontal = length(vec(accel.x, 0, accel.z))
    if horizontal > 7 then
        accel.x = accel.x * 7 / horizontal
        accel.z = accel.z * 7 / horizontal
    end
    accel.y = clamp(accel.y, -6, 8)

    -- The thrust that produces it, the tilt that points the body's up there,
    -- and how much of it the current tilt delivers.
    local force = scale(add(accel, vec(0, GRAVITY, 0)), MASS)
    local want_up = normalize(force)
    local collective = armed and math.max(dot(force, up), 0) or 0

    -- Attitude loop: angular acceleration towards the wanted up and heading, damped by the spin.
    local tilt_error = cross(up, want_up)
    local yaw_error = clamp(heading_error(forward, goal_heading), -0.6, 0.6)
    local alpha = sub(add(scale(tilt_error, 70), vec(0, 9 * yaw_error, 0)), scale(vec(w.x, w.y, w.z), 13))
    local torque_wanted = vec(dot(alpha, right) * INERTIA.x, dot(alpha, up) * INERTIA.y, dot(alpha, back) * INERTIA.z)

    -- Motors: mix, clamp, and follow the command with a spin-up lag.
    local commands = mix(collective, torque_wanted)
    local follow = 1 - math.exp(-dt / MOTOR_LAG)
    local total, torque = 0, vec(0, 0, 0)
    for i, m in ipairs(MOTORS) do
        self.thrust[i] = self.thrust[i] + (commands[i] - self.thrust[i]) * follow
        local t = self.thrust[i]
        total = total + t
        torque = add(torque, vec(-m.z * t, YAW_PER_NEWTON * m.spin * t, m.x * t))
    end

    -- What the motors deliver, from the body frame to the world.
    self:ApplyForce(up.x * total, up.y * total, up.z * total)
    local world_torque = add(add(scale(right, torque.x), scale(up, torque.y)), scale(back, torque.z))
    self:ApplyTorque(world_torque.x, world_torque.y, world_torque.z)

    if self.airborne and not self.manual then self.lap_time = self.lap_time + dt end
    animate(self, dt, armed)
    if self.ticks % 4 == 0 then sense(self, right, up, back) end
    if self.ticks % 8 == 0 then show(self, v) end
end
