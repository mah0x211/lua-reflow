require('luacov')
local testcase = require('testcase')
local assert = require('assert')
local newstate = require('newstate')

-- The metatables each C module creates.
local MODULES = {
    ['reflow.arena'] = {
        'reflow.arena',
    },
    ['reflow.compile'] = {
        'reflow.compile',
        'reflow.ir',
    },
    ['reflow.interpret'] = {
        'reflow.interpret',
    },
    ['reflow.pool'] = {
        'reflow.pool',
    },
    ['reflow.selector'] = {
        'reflow.selector',
    },
}

-- Load module with extra bytes of memory left, and load it again without a
-- limit when that failed. Returns whether the first load failed, and the
-- fields the metatables lack after the second one.
local function load_twice(module, metatables, extra)
    local source = string.format([[
        local memlimit = require('memlimit')
        local module, extra = '%s', %d
        local metatables = {'%s'}
        local registry = debug.getregistry()

        -- Load what the module depends on, and make its own load start over.
        require(module)
        for _, name in ipairs(metatables) do
            registry[name] = nil
        end
        package.loaded[module] = nil

        collectgarbage('collect')
        collectgarbage('collect')
        memlimit.maxsize(math.max(memlimit.used(), memlimit.minsize()) + extra)
        local loaded = pcall(require, module)
        memlimit.maxsize(0)
        if loaded then
            return false, ''
        end

        -- Lua 5.1 and LuaJIT mark a module that failed to load, and refuse to
        -- load it again.
        package.loaded[module] = nil
        require(module)
        local missing = ''
        for _, name in ipairs(metatables) do
            for _, field in ipairs({'__gc', '__metatable', '__index'}) do
                if registry[name][field] == nil then
                    missing = missing .. name .. field .. ' '
                end
            end
        end
        return true, missing
    ]], module, extra, table.concat(metatables, "', '"))
    local ok, failed, missing = assert(newstate.new()):dostring(source)
    if not ok then
        error(failed)
    end
    return failed, missing
end

function testcase.load_after_running_out_of_memory_completes_the_metatables()
    for module, metatables in pairs(MODULES) do
        local extra, failures = 0, 0
        while true do
            local failed, missing = load_twice(module, metatables, extra)
            if not failed then
                break
            end
            assert.equal(missing, '')
            failures = failures + 1
            extra = extra + 128
        end
        assert.greater(failures, 0)
    end
end

function testcase.values_stay_usable_when_their_module_is_loaded_again()
    local ok, html = assert(newstate.new()):dostring([[
        local compiler = require('reflow.compile')()
        local interpreter = require('reflow.interpret')()
        local selector = require('reflow.selector').compile('p')
        local ir = assert(compiler:compile('page', '<p x-text="$.a"></p>', 'x-', {}))
        for _, name in ipairs({'compile', 'interpret', 'selector'}) do
            package.loaded['reflow.' .. name] = nil
            require('reflow.' .. name)
        end
        assert(compiler:compile('page', '<p></p>', 'x-', {}))
        return interpreter:render('page', ir, {a = 'x'}, {}, {}, 1, selector)
    ]])
    assert.is_true(ok, html)
    assert.equal(html, '<p>x</p>')
end
