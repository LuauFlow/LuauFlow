--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Pool = require("@luauflow/pool")
local Host = require("@luauflow/host")

local Timer = {}
export type Entry = {
    due: number,
    sequence: number,
    index: number,
    byFrame: boolean,
    callback: (any) -> (),
    argument: any,
}

local times: { Entry } = {}
local frames: { Entry } = {}
local sequence = 0

local function noop(_: any) end

local entries = Pool.new(function(): Entry
    return { due = 0, sequence = 0, index = 0, byFrame = false, callback = noop, argument = nil }
end, function(entry: Entry)
    entry.callback, entry.argument = noop, nil
end)

local function earlier(a: Entry, b: Entry): boolean
    return a.due < b.due or (a.due == b.due and a.sequence < b.sequence)
end

local function siftUp(heap: { Entry }, index: number, entry: Entry)
    while index > 1 do
        local parent = index // 2
        if not earlier(entry, heap[parent]) then
            break
        end
        heap[index] = heap[parent]
        heap[index].index = index
        index = parent
    end
    heap[index], entry.index = entry, index
end

local function deterministicSiftDown(heap: { Entry }, index: number, entry: Entry)
    local size = #heap
    while index * 2 <= size do
        local child = index * 2
        if child < size and earlier(heap[child + 1], heap[child]) then
            child += 1
        end
        if not earlier(heap[child], entry) then
            break
        end
        heap[index] = heap[child]
        heap[index].index = index
        index = child
    end
    heap[index], entry.index = entry, index
end

-- Pop is the hottest operation when many coroutines wake on the same frame.
-- Preserve the (due, sequence) order while reading each candidate only once.
local function fastSiftDown(heap: { Entry }, index: number, entry: Entry)
    local size, due, order = #heap, entry.due, entry.sequence
    while index * 2 <= size do
        local child = index * 2
        local best = heap[child]
        local nextDue = best.due
        if child < size then
            local right = heap[child + 1]
            local rightDue = right.due
            if rightDue < nextDue or (rightDue == nextDue and right.sequence < best.sequence) then
                best, nextDue = right, rightDue
                child += 1
            end
        end
        if nextDue > due or (nextDue == due and best.sequence >= order) then break end
        heap[index], best.index = best, index
        index = child
    end
    heap[index], entry.index = entry, index
end

local siftDown: ({ Entry }, number, Entry) -> () = if Host.bindings and Host.bindings.det then deterministicSiftDown else fastSiftDown
local function remove(heap: { Entry }, entry: Entry)
    local size, index = #heap, entry.index
    local tail = heap[size]
    heap[size] = nil
    entry.index = 0
    if index < size then
        if index > 1 and earlier(tail, heap[index // 2]) then
            siftUp(heap, index, tail)
        else
            siftDown(heap, index, tail)
        end
    end
end

function Timer.schedule(due: number, byFrame: boolean, callback: (any) -> (), argument: any): Entry
    assert(due >= 0 and due < math.huge, "Invalid timer deadline")
    sequence += 1
    local entry = Pool.acquire(entries)
    entry.due, entry.byFrame, entry.sequence = due, byFrame, sequence
    entry.callback, entry.argument = callback, argument
    local heap = if byFrame then frames else times
    siftUp(heap, #heap + 1, entry)
    return entry
end

function Timer.cancel(entry: Entry)
    if entry.index > 0 then
        remove(if entry.byFrame then frames else times, entry)
        Pool.release(entries, entry)
    end
end

local function fire(heap: { Entry }, now: number)
    while #heap > 0 and heap[1].due <= now do
        local entry = heap[1]
        local callback, argument = entry.callback, entry.argument
        remove(heap, entry)
        Pool.release(entries, entry)
        callback(argument)
    end
end

function Timer.fire(now: number, stepCount: number)
    fire(times, now)
    fire(frames, stepCount)
end

return Timer
