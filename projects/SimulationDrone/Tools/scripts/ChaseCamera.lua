-- Follows the drone from behind and slightly above, like a chase pilot.
--
-- The camera trails the drone's direction of travel when it is moving and its
-- nose when it hovers, eases towards that spot instead of snapping, and looks
-- a little ahead of the drone so turns read before they happen.

local DISTANCE = 3.6 -- m behind
local HEIGHT = 1.1   -- m above
local EASE = 3.5     -- 1/s, how quickly the camera catches up

local function length(x, y, z) return math.sqrt(x * x + y * y + z * z) end

function OnCreate(self)
    self.target = Find("Drone")
    self.ahead_x, self.ahead_z = 0, -1
    local p = self:GetPosition()
    self.x, self.y, self.z = p.x, p.y, p.z
end

function OnUpdate(self, dt)
    if not self.target or not self.target:IsValid() then return end
    local p = self.target:GetPosition()
    local v = self.target:GetLinearVelocity()

    -- Which way is "ahead": the horizontal velocity once there is some, eased so a jink does not whip the view.
    local flat = length(v.x, 0, v.z)
    if flat > 1.5 then
        local blend = 1 - math.exp(-dt * 2.5)
        self.ahead_x = self.ahead_x + (v.x / flat - self.ahead_x) * blend
        self.ahead_z = self.ahead_z + (v.z / flat - self.ahead_z) * blend
        local l = length(self.ahead_x, 0, self.ahead_z)
        self.ahead_x, self.ahead_z = self.ahead_x / l, self.ahead_z / l
    end

    local goal_x = p.x - self.ahead_x * DISTANCE
    local goal_y = math.max(p.y + HEIGHT, 1.0)
    local goal_z = p.z - self.ahead_z * DISTANCE
    local ease = 1 - math.exp(-dt * EASE)
    self.x = self.x + (goal_x - self.x) * ease
    self.y = self.y + (goal_y - self.y) * ease
    self.z = self.z + (goal_z - self.z) * ease
    self:SetPosition(self.x, self.y, self.z)

    -- Look at a point a third of a second ahead of the drone.
    local lx = p.x + v.x * 0.3 - self.x
    local ly = p.y + v.y * 0.3 - self.y
    local lz = p.z + v.z * 0.3 - self.z
    local l = length(lx, ly, lz)
    if l > 1e-3 then
        self:SetRotation(math.asin(ly / l), math.atan(-lx, -lz), 0)
    end
end
