--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Clock = { now = 0, frame = 0, dt = 0, stepCount = 0 }

function Clock.advance(dt: number, frame: number)
    Clock.now += dt
    Clock.dt = dt
    Clock.frame = frame
    Clock.stepCount += 1
end

return Clock
