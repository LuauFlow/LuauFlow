local H = require("@luauflow/hfsm")
local S = require("@luauflow/scheduler")
local LF = require("@luauflow/core")
local Step = require("@luauflow/step")
local fields = {"item", "list"}
local child = {fields={"v"}}
local shape = {children={item=child, list={element=child}}}
local marker = LF.name("Snapshot")
local data = {item={v=10}, list={{v=1}}}
local second = {v=2}
setmetatable(data.list,{__len=function() error("unexpected payload __len") end})
local bad, steady, count
local function post(ctx, name, value, long)
    data.item.v = value
    data.list[2] = if long then second else nil
    H.post(ctx, name, data, fields, shape)
end
local function register(name, state)
    H.register(LF.name(name), H.define({name=name, initial="A", stateNames={"A"}, states={A=state}}))
end
register("Queue", {
    enter=function(ctx) post(ctx,"Got",10,true) post(ctx,"Got",20,false) end,
    eventNames={"Got"}, on={Got=function(ctx, payload)
        assert(#payload.list == (if payload.item.v==10 then 2 else 1))
        assert(LF.emitSignal(ctx,marker,payload.item.v))
        table.freeze(payload.item)
        setmetatable(payload, {__newindex=function() error("leaked callback metatable") end})
    end},
})
register("Wait", {run=function(ctx)
    post(ctx,"Read",37+ctx.spawnFlags,ctx.spawnFlags==0)
    local evt = assert(S.waitEvent(ctx,"Read"))
    assert(#evt.list == 2-ctx.spawnFlags and evt.list[1].v == 1)
    assert(LF.emitSignal(ctx,marker,evt.item.v))
    if ctx.spawnFlags==0 then
        table.freeze(evt)
        table.freeze(evt.item)
        steady,count=ctx,0
        while true do
            post(ctx,"Again",19,true)
            local nextEvent=assert(S.waitEvent(ctx,"Again"))
            assert(nextEvent.item.v==19 and nextEvent.list[2].v==2)
            count+=1
        end
    end
end})
local cycle = {}
cycle.item = cycle
local invalid = {item=buffer.create(1)}
local sparse = {list={[1]=1, [3]=3}}
register("Rejected", {enter=function(ctx)
    bad=ctx
    assert(not pcall(H.post,ctx,"Cycle",cycle,fields,shape))
    assert(not pcall(H.post,ctx,"Mutable",invalid,fields,shape))
    if not (table :: any).foreach then
        assert(not pcall(H.post,ctx,"Sparse",sparse,fields))
        H.post(ctx,"Bad",data,fields)
    else
        H.post(ctx,"Plain",data)
    end
end})
Step.onPostStep(function()
    if LF.frame() >= 3 then
        assert(not steady._faulted and count==LF.frame()-2)
        assert(bad._faulted == (not (table :: any).foreach))
    end
end)
