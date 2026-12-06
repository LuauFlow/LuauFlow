--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Pool = {}

export type Pool<T> = {
    free: { T },
    create: () -> T,
    reset: ((T) -> ())?,
}

function Pool.new<T>(create: () -> T, reset: ((T) -> ())?): Pool<T>
    return { free = {}, create = create, reset = reset }
end

function Pool.acquire<T>(pool: Pool<T>): T
    local index = #pool.free
    if index == 0 then
        return pool.create()
    end
    local item = pool.free[index]
    pool.free[index] = nil
    return item
end

function Pool.release<T>(pool: Pool<T>, item: T)
    if pool.reset then
        pool.reset(item)
    end
    table.insert(pool.free, item)
end

return Pool
