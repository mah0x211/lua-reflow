require('luacov')
local testcase = require('testcase')
local assert = require('assert')
local newstate = require('newstate')

-- Runs one operation with every amount of memory from none up to what it
-- needs. A failure must be an error about memory, and leave the engine usable;
-- a success must give the right result.
local SOURCE = [==[
local memlimit = require('memlimit')
local reflow = require('reflow')

-- A template that uses every directive and kind of expression.
local PART = '<em x-text=".p.y"></em><b x-html="$.html"></b>'
local PAGE = [[
<!DOCTYPE html><!-- note -->
<div id="top" class="box main" x-data="x: {y: 1, l: [1, 's', null, {z: 2.5}]}, n: 3">
<p x-if="$.a == 2" x-text="$.name">t</p><p x-elseif="$.b">b</p><p x-else>c</p>
<section x-match="$.kind"><b x-case="'k'">k</b><b x-case="'v'">v</b>
<b x-nocase>n</b></section>
<a class="link" x-bind:href="$.url" x-bind:title="$.none ?? 'title'"
 x-bind:hidden="!$.a" x-bind:data-n="@n">link</a>
<ul><li class="item" x-each="v, k in $.list"
 x-with="w = {v: .v, ['k']: [.k, @n]}, u = .k"><i x-text=".w.v"></i>
<s x-break-if=".k > 3"></s></li></ul>
<ol><li x-for="i = 1, 6, 2"
 x-text="join(.i, $.name, .i >= 3 && .i < 9 ? 'big' : 'small')"></li></ol>
<div x-include="'part'" x-with="p = @x"></div>
<template><svg><path d="M0"/></svg></template><br><input type=text disabled>
</div>]]
-- Only the last selector matches: a partial render returns one element.
local SELECTOR = 'p.none > i, a.link[href^="#"], section u, ' ..
                     'ol li:nth-child(9), ul.none li:last-child, #top > br'
local DATA = {
    a = 1,
    name = 'na<me',
    kind = 'v',
    url = '/u?a&b',
    list = {'p', 'q', 'r', 's', 't'},
    html = '<u>h</u>',
}
local CONFIG = {
    helpers = {
        join = function(...)
            return table.concat({...}, '-')
        end,
    },
}

local function must(v, err)
    if not v then
        error(tostring(err), 2)
    end
    return v
end

local function new_engine()
    local engine = must(reflow.new(CONFIG))
    must(engine:compile('part', PART))
    return engine
end

-- Returns the number of failures. setup returns the engine for one attempt,
-- and op is attempted on it with step more bytes each time, from none or only
-- through the last bytes of what it needs.
local function sweep(page, step, setup, op, last)
    local good = new_engine()
    must(good:compile('page', page))
    local all = must(good:render('page', DATA))
    local one = must(good:render('page', DATA, SELECTOR))
    local want = op == 'compile' and true or op == 'render' and all or one
    local ops = {
        compile = function(engine)
            return engine:compile('page', page)
        end,
        render = function(engine)
            return engine:render('page', DATA)
        end,
        select = function(engine)
            return engine:render('page', DATA, SELECTOR)
        end,
    }

    local function attempt(extra)
        local engine = setup(page)
        collectgarbage('collect')
        collectgarbage('collect')
        memlimit.maxsize(math.max(memlimit.used(), memlimit.minsize()) + extra)
        local called, out, err = pcall(ops[op], engine)
        memlimit.maxsize(0)

        if called and out then
            must(out == want, 'wrong result')
            return true
        elseif not called then
            must(tostring(out):find('not enough memory', 1, true), out)
        else
            must(tostring(err):find('] out of memory', 1, true), err)
        end
        if op == 'compile' then
            must(engine:compile('page', page))
        end
        must(must(engine:render('page', DATA)) == all, 'wrong render')
        must(must(engine:render('page', DATA, SELECTOR)) == one,
             'wrong partial render')
    end

    local first = 0
    if last then
        local few, enough = 0, 8 * 1024 * 1024
        while enough - few > step do
            local extra = math.floor((few + enough) / 2)
            if attempt(extra) then
                enough = extra
            else
                few = extra
            end
        end
        first = math.max(enough - last, 0)
    end
    for n = 0, 8 * 1024 * 1024 / step do
        if attempt(first + n * step) then
            return n
        end
    end
    error('never succeeded')
end

-- The memory comes in chunks of 16 KB, so what is put before the page moves the
-- point where the next chunk is needed through the whole page: each operator
-- takes tens of bytes in the compiled template, and text takes its length in
-- the output.
local function after_operators(count)
    return '<i x-if="' .. string.rep('!', count) .. '1"></i>' .. PAGE
end

local function after_text(len)
    return string.rep('x', len) .. PAGE
end
]==]

local function run(body)
    local state = assert(newstate.new())
    local ok, failures = state:dostring(SOURCE .. body)
    if not ok then
        error(failures)
    end
    assert.greater(failures, 0)
end

function testcase.first_compile_survives_running_out_of_memory_anywhere()
    run([[
        return sweep(PAGE, 1024, new_engine, 'compile')
    ]])
end

function testcase.later_compiles_survive_running_out_of_memory_anywhere()
    run([[
        local failures = 0
        for count = 0, 256 do
            local page = after_operators(count)
            local engine = new_engine()
            failures = failures + sweep(page, 4096, function()
                engine:clear('page')
                return engine
            end, 'compile', 48 * 1024)
        end
        return failures
    ]])
end

for _, op in ipairs({
    'render',
    'select',
}) do
    testcase[op .. '_survives_running_out_of_memory_anywhere'] = function()
        run(string.format([[
            local failures = 0
            local function setup(page)
                local engine = new_engine()
                must(engine:compile('page', page))
                return engine
            end
            failures = sweep(PAGE, 128, setup, '%s')
            -- The output buffer doubles at 16 KB, somewhere in the page.
            for len = 15 * 1024, 16 * 1024, 16 do
                failures = failures + sweep(after_text(len), 4096, setup, '%s')
            end
            return failures
        ]], op, op))
    end
end

function testcase.templates_are_registered_completely_or_not_at_all()
    run([[
        local failures = 0
        local engine = must(reflow.new(CONFIG))
        local function compile(name)
            return engine:compile(name, '<p>text</p>')
        end
        -- A compile needs more memory than the registration that follows, which
        -- therefore fails only when the template is compiled already.
        must(compile('t'))
        local ir = engine._templates.t
        engine:clear()
        engine._compiler = {
            compile = function()
                return ir
            end,
            retained = function()
                return 0
            end,
        }
        local function clear()
            return engine:clear()
        end
        -- Attempts fn with more memory each time, and returns after a success.
        local function attempt(check, fn, ...)
            for extra = 0, 1024 * 1024, 8 do
                collectgarbage('collect')
                collectgarbage('collect')
                memlimit.maxsize(math.max(memlimit.used(), memlimit.minsize()) +
                                     extra)
                local called, out = pcall(fn, ...)
                memlimit.maxsize(0)
                if called and out then
                    return
                end
                failures = failures + 1
                check()
            end
            error('never succeeded')
        end

        -- The tables of the engine grow with some of the templates.
        for count = 1, 9 do
            local name = 't' .. count
            local function check()
                must(#engine:templates() == count - 1, 'name was registered')
                must(not engine:render(name), 'template was registered')
                must(engine:memory().templates > 0 or count == 1, 'no memory')
            end
            attempt(check, compile, name)
            must(#engine:templates() == count, 'name is missing')
            must(engine:render(name) == '<p>text</p>', 'wrong result')
        end

        attempt(function()
            must(#engine:templates() == 9 and engine:render('t9'),
                 'only a part was cleared')
        end, clear)
        must(#engine:templates() == 0 and not engine:render('t9'),
             'not cleared')
        return failures
    ]])
end
