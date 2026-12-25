require('luacov')
local testcase = require('testcase')
local assert = require('assert')
local newstate = require('newstate')
local reflow = require('reflow')
local rep = string.rep
local unpack = table.unpack or _G.unpack

local function render(html, data, helpers)
    local engine = assert(reflow.new({
        helpers = helpers,
    }))
    assert.is_true(engine:compile('page', html))
    return engine:render('page', data)
end

-- Calls fn where about 8000 more stack slots can be used. Lua 5.1 and LuaJIT
-- give each C function that many; later versions limit only the whole stack.
local function call_near_stack_limit(fn, ...)
    if _VERSION == 'Lua 5.1' then
        return fn(...)
    end
    local args = {
        ...,
    }
    return (function(...)
        -- Not a tail call, which would drop the values that fill the stack.
        local out, err = fn(unpack(args))
        return out, err
    end)(unpack({}, 1, 1000000 - 8000))
end

function testcase.too_deep_nesting_is_reported_as_such_at_any_depth()
    local expression = 'expression is too deeply nested'
    local loops = 'loops are too deeply nested'
    local data = {
        list = {
            1,
        },
    }
    for _, case in ipairs({
        -- the start of each level, the innermost content, the end of each
        -- level, and the error; one more level is one more stack slot or two
        {
            '[',
            '1',
            ']',
            expression,
        },
        {
            '[0, ',
            "'s'",
            ']',
            expression,
        },
        {
            '{a: ',
            '1',
            '}',
            expression,
        },
        {
            '(1 == ',
            '1',
            ')',
            expression,
        },
        {
            '<i x-for="n = 1, 1" x-data="v: [1]">',
            'x',
            '</i>',
            loops,
        },
        {
            '<i x-each="v in $.list" x-with="w = [.v]">',
            'x',
            '</i>',
            loops,
        },
    }) do
        local open, content, close, message = unpack(case)
        local function try(depth)
            local html = rep(open, depth) .. content .. rep(close, depth)
            if message == expression then
                html = '<i x-if="' .. html .. '"></i>'
            end
            local out, err = call_near_stack_limit(render, html, data)
            return out and true or err.message.message
        end

        -- Look at every depth from the first one that fails, since the slots
        -- that are left then differ.
        local good, bad = 1, 16000
        assert.is_true(try(good))
        assert.equal(try(bad), message)
        while bad - good > 1 do
            local depth = math.floor((good + bad) / 2)
            if try(depth) == true then
                good = depth
            else
                bad = depth
            end
        end
        for depth = bad, bad + 8 do
            assert.equal(try(depth), message)
        end
    end
end

function testcase.elements_nest_deeply_with_any_directive_but_loops()
    local depth = 20000
    for _, case in ipairs({
        {
            '<i>',
            '</i>',
            '<i>',
            '</i>',
        },
        {
            '<i x-if="1">',
            '</i>',
            '<i>',
            '</i>',
        },
        {
            '<i x-if="0"></i><i x-else>',
            '</i>',
            '<i>',
            '</i>',
        },
        {
            '<i x-data="a: [1]">',
            '</i>',
            '<i>',
            '</i>',
        },
        {
            '<i x-with="a = 1">',
            '</i>',
            '<i>',
            '</i>',
        },
        {
            '<i x-match="1"><b x-case="1">',
            '</b></i>',
            '<i><b>',
            '</b></i>',
        },
        {
            '<template>',
            '</template>',
            '<template>',
            '</template>',
        },
    }) do
        local out, err = render(rep(case[1], depth) .. 'x' ..
                                    rep(case[2], depth))
        assert.is_nil(err)
        assert.is_true(out == rep(case[3], depth) .. 'x' .. rep(case[4], depth))
    end
end

function testcase.many_siblings_branches_and_iterations_are_rendered()
    local count = 20000
    local list, branches, cases, binds = {}, {}, {}, {}
    for i = 1, count do
        list[i] = i
        branches[i] = '<i x-elseif="$.n == ' .. i .. '">' .. i .. '</i>'
        cases[i] = '<b x-case="' .. i .. '">' .. i .. '</b>'
    end
    for i = 1, 200 do
        binds[i] = 'x-bind:a' .. i .. '="$.n"'
    end
    local last = tostring(count)

    assert.is_true(render(rep('<p x-text="$.n"></p>', count), {
        n = 1,
    }) == rep('<p>1</p>', count))
    assert.equal(render('<i x-if="0"></i>' .. table.concat(branches), {
        n = count,
    }), '<i>' .. last .. '</i>')
    assert.equal(render('<i x-match="$.n">' .. table.concat(cases) .. '</i>', {
        n = count,
    }), '<i><b>' .. last .. '</b></i>')
    assert.equal(render('<i ' .. table.concat(binds, ' ') .. '></i>', {
        n = 1,
    }),
                 '<i' ..
                     table.concat(binds, ''):gsub('x%-bind:(a%d+)="%$%.n"',
                                                  ' %1="1"') .. '></i>')
    assert.is_true(render('<p x-each="v in $.list" x-text=".v"></p>', {
        list = list,
    }) == '<p>' .. table.concat(list, '</p><p>') .. '</p>')
end

function testcase.memory_does_not_grow_with_repeated_use()
    local ok, growth, held = assert(newstate.new()):dostring([[
        local memlimit = require('memlimit')
        local reflow = require('reflow')
        local engine = assert(reflow.new({}))
        local html = '<ul x-data="a: [1, 2]"><li x-each="v in $.l" ' ..
                         'x-text=".v">x</li></ul><p x-if="$.n">y</p>'
        local data = {l = {1, 2, 3}, n = 1}

        local function use(count)
            for i = 1, count do
                assert(engine:compile('page', html))
                assert(engine:compile('part' .. i, '<p>part</p>'))
                assert(engine:render('page', data))
                assert(engine:render('page', data, 'p'))
                -- A new selector each time also replaces cached ones.
                assert(engine:render('page', data, 'p, #i' .. i))
                assert(not engine:compile('bad', '<p x-if="(">x</p>'))
                assert(not engine:render('page', {l = 1}))
                engine:clear()
            end
            collectgarbage('collect')
            collectgarbage('collect')
            local memory = engine:memory()
            return memlimit.used(), memory.compile + memory.render
        end

        local used, held = use(1000)
        local used2, held2 = use(1000)
        return used2 - used, held2 - held
    ]])
    assert.is_true(ok, growth)
    assert.less(growth, 16 * 1024)
    assert.equal(held, 0)
end

function testcase.template_stays_alive_when_a_helper_drops_it()
    local engine
    engine = assert(reflow.new({
        helpers = {
            drop = function(v)
                -- The render still reads both templates.
                engine:clear()
                collectgarbage('collect')
                collectgarbage('collect')
                assert(engine:compile('other' .. v, rep('<p>other</p>', 100)))
                return v
            end,
        },
    }))
    assert.is_true(engine:compile('part', '<b x-text="drop(.v)">x</b><s>s</s>'))
    assert.is_true(engine:compile('page',
                                  '<ul><li x-each="v in $.list" x-text="drop(.v)">x</li></ul>' ..
                                      '<p x-include="\'part\'" x-with="v = 4"></p><i>end</i>'))
    local out, err = engine:render('page', {
        list = {
            1,
            2,
            3,
        },
    })
    assert.is_nil(err)
    assert.equal(out, '<ul><li>1</li><li>2</li><li>3</li></ul>' ..
                     '<p><b>4</b><s>s</s></p><i>end</i>')
end
