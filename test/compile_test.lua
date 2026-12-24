require('luacov')
local testcase = require('testcase')
local assert = require('assert')
local errorlib = require('error')
local reflow_error = require('reflow.error')
local compiler = require('reflow.compile')()
local function compile(...)
    return compiler:compile(...)
end
local newstate = require('newstate')

local function assert_compile_error(err, template_name)
    assert.equal(type(err), 'table')
    assert.rawequal(errorlib.typeof(err), reflow_error.ECOMPILE)
    assert.equal(err.op, 'reflow.compile')
    if template_name ~= nil then
        assert.equal(type(err.meta), 'table')
        assert.equal(err.meta.template_name, template_name)
    end
end

local function compile_ok(name, html, prefix, helper_names)
    local result, err = compile(name, html, prefix or 'x-', helper_names or {})
    assert.not_nil(result, err)
    assert.equal(type(result), 'userdata')
    assert.equal(getmetatable(result), 'reflow.ir')
    return result
end

local function run(source)
    local state = assert(newstate.new())
    return state:dostring(source)
end

function testcase.module_returns_a_function_that_creates_compilers()
    local new = require('reflow.compile')
    assert.equal(type(new), 'function')

    local first, second = new(), new()
    assert.equal(type(first), 'userdata')
    assert.equal(getmetatable(first), 'reflow.compile')
    assert.not_equal(tostring(first), tostring(second))
    assert.equal(type(first.compile), 'function')

    local ok, err = pcall(first.compile, io.stdout, 'page', '', 'x-', {})
    assert.is_false(ok)
    assert.match(err, 'reflow.compile')
end

function testcase.success_returns_one_new_ir_userdata_each_time()
    local values = {
        compile('page', '<main>hello</main>', 'x-', {}),
    }
    assert.equal(#values, 1)
    assert.equal(type(values[1]), 'userdata')
    assert.equal(getmetatable(values[1]), 'reflow.ir')

    local second = compile_ok('page', '<main>hello</main>')
    assert.not_equal(tostring(values[1]), tostring(second))
end

function testcase.accepts_basic_html_notification_cases()
    local cases = {
        '',
        'plain text',
        '<!DOCTYPE html><main>body</main>',
        '<DIV ID="first" id=second disabled>body</DIV>',
        '<p>a &amp; b</p>',
        '<main><!-- note --><p>日本語🙂</p></main>',
        '<custom-element data-value="ok">custom</custom-element>',
        '<svg viewBox="0 0 1 1"><path d="M0 0"/></svg>',
        '<main><p>implicitly closed</main></orphan>',
        '</orphan><section>kept',
        '<section/>self-closing mark is not an HTML close',
        '<div data-value=">">quoted &gt; value</div>',
        '<p>a\0b</p>',
    }

    for i, html in ipairs(cases) do
        compile_ok('case-' .. i, html)
    end
end

function testcase.accepts_markup_like_text_in_raw_text_and_rcdata_elements()
    local cases = {
        '<script>const html = "<div x-unknown>";</script>',
        '<style>.item::before { content: "<div x-unknown>"; }</style>',
        '<textarea><div x-unknown></textarea>',
        '<title><div x-unknown></title>',
    }

    for i, html in ipairs(cases) do
        compile_ok('raw-text-' .. i, html)
    end
end

function testcase.accepts_many_attributes_without_a_fixed_limit()
    local attrs = {}
    for i = 1, 160 do
        attrs[i] = ' DATA-VALUE="' .. i .. '"'
    end
    compile_ok('attributes', '<div' .. table.concat(attrs) .. '>ok</div>', 'x-')
end

function testcase.accepts_deep_html_without_a_fixed_limit()
    local depth = 2000
    local html = string.rep('<i>', depth) .. 'leaf' .. string.rep('</i>', depth)
    compile_ok('deep', html)
end

function testcase.compile_accepts_x_data_json5_values()
    local cases = {
        '<div x-data></div>',
        [[<div x-data="scope: 'value'"></div>]],
        [[<div x-data="scope: { key: 'value' }"></div>]],
        [[<div x-data="scope: { key: 'value', }"></div>]],
        '<div x-data="scope: 0x2a"></div>',
        [[<div x-data="scope: /* comment */ 'value'"></div>]],
        '<div x-data="scope: [1, 2,]"></div>',
        '<div x-data="scope: null"></div>',
        '<div x-data="scope: +.5"></div>',
        '<div x-data="scope: -0"></div>',
        '<div x-data="scope: NaN"></div>',
        '<div x-data="scope: Infinity"></div>',
    }

    for i, html in ipairs(cases) do
        compile_ok('x-data-json5-' .. i, html)
    end
end

function testcase.compile_accepts_deep_x_data_without_c_recursion()
    local depth = 2000
    local html = '<div x-data="scope: ' .. string.rep('[', depth) .. '0' ..
                     string.rep(']', depth) .. '"></div>'
    compile_ok('deep-x-data', html)
end

function testcase.compile_rejects_duplicate_x_data()
    local result, err = compile('duplicate-x-data',
                                '<div x-data="scope: 1" x-data="scope: 2">' ..
                                    '</div>', 'x-', {})
    assert.is_nil(result)
    assert_compile_error(err, 'duplicate-x-data')
    assert.equal(err.message.message, 'duplicate x-data on element')
    assert.equal(err.meta.attribute, 'x-data')
    assert.equal(err.meta.line, 1)
    assert.equal(err.meta.column, 1)
    assert.match(err.meta.snippet, '<div x-data="scope: 1" x-data="scope: 2">')
    assert.equal(err.meta.element, '<div>')
end

function testcase.compile_rejects_invalid_x_data_with_source_context()
    local html = table.concat({
        '<main>',
        '  <div x-data="scope: {"></div>',
        '</main>',
    }, '\n')
    local result, err = compile('invalid-x-data', html, 'x-', {})
    assert.is_nil(result)
    assert_compile_error(err, 'invalid-x-data')
    assert.equal(err.message.message, 'x-data: invalid JSON5')
    assert.equal(err.meta.attribute, 'x-data')
    assert.equal(err.meta.line, 2)
    assert.equal(err.meta.column, 3)
    assert.match(err.meta.snippet, '<div x-data="scope: {">')
    assert.equal(err.meta.element, '<div>')
    assert.rawequal(errorlib.typeof(errorlib.unwrap(err)), reflow_error.EREFLOW)
end

function testcase.compile_rejects_unknown_directives()
    -- Expected messages were produced by the JavaScript version.
    for html, attribute in pairs({
        ['<p x-bogus="1"></p>'] = 'x-bogus',
        ['<p x-="1"></p>'] = 'x-',
        ['<p x-text-x="1"></p>'] = 'x-text-x',
        ['<p x-break-iff="1"></p>'] = 'x-break-iff',
    }) do
        local result, err = compile('unknown', html, 'x-', {})
        assert.is_nil(result)
        assert_compile_error(err, 'unknown')
        assert.equal(err.message.message,
                     'unknown directive "' .. attribute .. '"')
        assert.equal(err.meta.attribute, attribute)
        assert.equal(err.meta.element, '<p>')
    end

    local result, err = compile('unknown', '<main>\n  <p r-bogus></p></main>',
                                'r-', {})
    assert.is_nil(result)
    assert.equal(err.message.message, 'unknown directive "r-bogus"')
    assert.equal(err.meta.line, 2)
    assert.equal(err.meta.column, 3)
end

function testcase.result_remains_owned_after_input_values_are_collected()
    local result
    do
        local name = table.concat({
            'owned',
            '-name',
        })
        local html = table.concat({
            '<article>',
            'owned html',
            '</article>',
        })
        result = compile_ok(name, html)
    end
    collectgarbage('collect')
    collectgarbage('collect')
    assert.equal(type(result), 'userdata')
    assert.equal(getmetatable(result), 'reflow.ir')
end

function testcase.ir_refers_to_the_html_instead_of_copying_it()
    -- The spaces inside the start tag are part of the HTML but of no node, so
    -- only a copy of the HTML could make the IR as large as they are.
    local ok, grown, intact = run([[
        local compiler = require('reflow.compile')()
        local size = 4 * 1024 * 1024
        local function source()
            return '<p' .. string.rep(' ', size) .. 'id="a">x</p>'
        end
        assert(compiler:compile('page', '<p>x</p>', 'x-', {}))
        local html = source()
        collectgarbage('collect')
        collectgarbage('collect')
        local before = collectgarbage('count')
        local ir = assert(compiler:compile('page', html, 'x-', {}))
        collectgarbage('collect')
        collectgarbage('collect')
        local grown = collectgarbage('count') - before

        -- The IR keeps the string alive on its own.
        html = nil
        collectgarbage('collect')
        collectgarbage('collect')
        local others = {}
        for i = 1, 4 do
            others[i] = string.rep(tostring(i), size + 16)
        end
        return grown, ir:to_table().html == source()
    ]])
    assert.is_true(ok, grown)
    assert.less(grown, 1024)
    assert.is_true(intact)
end

function testcase.ir_packs_its_nodes_and_strings()
    -- An element with an attribute and a text is about 400 bytes of structures,
    -- strings and index entries on a 64-bit system. Rounding every block up, or
    -- keeping a header for each, would exceed the limit.
    local ok, per_element = run([[
        local compiler = require('reflow.compile')()
        local count = 5000
        local html = string.rep('<b class="a">x</b>', count)
        assert(compiler:compile('page', '<p>x</p>', 'x-', {}))
        collectgarbage('collect')
        collectgarbage('collect')
        local before = collectgarbage('count')
        local ir = assert(compiler:compile('page', html, 'x-', {}))
        collectgarbage('collect')
        collectgarbage('collect')
        local grown = collectgarbage('count') - before
        assert(ir)
        return grown * 1024 / count
    ]])
    assert.is_true(ok, per_element)
    assert.less(per_element, 480)
end

function testcase.rejects_invalid_input_contract_with_compile_errors()
    local invalid = {
        function()
            return compile(nil, '', 'x-', {})
        end,
        function()
            return compile('', '', 'x-', {})
        end,
        function()
            return compile('page', 1, 'x-', {})
        end,
        function()
            return compile('page', '', false, {})
        end,
        function()
            return compile('page', '', 'x-', nil)
        end,
        function()
            return compile('page', '', 'x-', {
                [1] = true,
            })
        end,
    }

    for _, invoke in ipairs(invalid) do
        local result, err = invoke()
        assert.is_nil(result)
        assert_compile_error(err)
    end
end

function testcase.rejects_configured_prefix_attributes_without_downgrading()
    local result, err = compile('page', '<div X-UNKNOWN="value"></div>', 'x-',
                                {})
    assert.is_nil(result)
    assert_compile_error(err, 'page')
    assert.equal(err.meta.attribute, 'x-unknown')

    result, err = compile('empty-prefix', '<div id="value"></div>', '', {})
    assert.is_nil(result)
    assert_compile_error(err, 'empty-prefix')
    assert.equal(err.meta.attribute, 'id')

    compile_ok('different-prefix', '<div x-unknown="value"></div>', 'r-')
end

function testcase.callback_failure_cleans_the_lexbor_session_for_the_next_call()
    local result, err = compile('rejected', '<div x-unknown></div>', 'x-', {})
    assert.is_nil(result)
    assert_compile_error(err, 'rejected')

    compile_ok('recovered', '<div>ok</div>')
end

function testcase.compiler_compiles_again_after_each_kind_of_failure()
    local instance = require('reflow.compile')()
    local source = '<div x-data="a: [1, 2]" x-with="b = $.a">' ..
                       '<p x-if="$.a" x-text="$.b">x</p></div>'
    local expected = assert(instance:compile('page', source, 'x-', {}))
    local invalid = {
        '<p x-data="a: ["></p>',
        '<p x-text="$.a +"></p>',
        '<p x-text="missing($.a)"></p>',
        '<p x-with="a = 1, a = 2"></p>',
        '<p x-unknown="1"></p>',
        '<p x-else>x</p>',
    }

    for _, html in ipairs(invalid) do
        local result, err = instance:compile('broken', html, 'x-', {})
        assert.is_nil(result)
        assert_compile_error(err, 'broken')

        local again = assert(instance:compile('page', source, 'x-', {}))
        assert.equal(again:to_table(), expected:to_table())
    end
end

function testcase.ir_outlives_its_compiler_and_later_compiles()
    local instance = require('reflow.compile')()
    local source = '<p x-data="a: \'one\'" x-text="$.a">x</p>'
    local first = assert(instance:compile('first', source, 'x-', {}))
    local expected = first:to_table()

    for i = 1, 20 do
        assert(instance:compile('other', '<b x-data="z: [' .. i ..
                                    ']" x-text="$.z">y</b>', 'x-', {}))
    end
    instance = nil -- luacheck: ignore
    collectgarbage('collect')
    collectgarbage('collect')
    assert.equal(first:to_table(), expected)
end

function testcase.compile_from_a_finalizer_is_refused_while_compiling()
    local ok, refused, intact = run([[
        local instance = require('reflow.compile')()
        local errorlib = require('error')
        local errors = require('reflow.error')
        local html = string.rep('<p x-text="$.a">x</p>', 2000)
        local refused, running = 0, false
        local garbage

        -- Every finalizer leaves garbage for the next collection, so that
        -- finalizers keep running until the compile ends.
        local function finalize()
            if not running then
                return
            end
            garbage()
            local ir, err = instance:compile('inner', '<b x-text="$.b">y</b>',
                                             'x-', {})
            if ir then
                return
            elseif errorlib.typeof(err) == errors.ECOMPILE and
                tostring(err):find('compiler is already compiling', 1, true) then
                refused = refused + 1
            else
                error(err)
            end
        end
        function garbage()
            if newproxy then
                getmetatable(newproxy(true)).__gc = finalize
            else
                setmetatable({}, {__gc = finalize})
            end
        end

        -- Create the garbage with the collector stopped, and let every
        -- allocation of the compile advance the collector.
        collectgarbage('setpause', 0)
        collectgarbage('setstepmul', 10000)
        local intact = true
        for _ = 1, 20 do
            collectgarbage('stop')
            for _ = 1, 50 do
                garbage()
            end
            running = true
            collectgarbage('restart')
            local ir = instance:compile('outer', html, 'x-', {})
            running = false
            intact = intact and ir ~= nil
        end
        return refused, intact
    ]])
    assert.is_true(ok, refused)
    assert.greater(refused, 0)
    assert.is_true(intact)
end

function testcase.compact_drops_the_memory_until_the_limit()
    local instance = require('reflow.compile')()
    assert.equal(instance:retained(), 0)
    assert.equal(instance:compact(0), 0)
    -- enough open elements to take several chunks
    local html = string.rep('<p>', 4000) .. '<b x-text="$.a">x</b>'
    assert(instance:compile('page', html, 'x-', {}))
    local held = instance:retained()
    assert.greater(held, 0)

    assert.equal(instance:compact(held), held)
    local rest = instance:compact(held - 1)
    assert.less(rest, held)
    assert.greater(rest, 0)
    assert.equal(instance:retained(), rest)
    assert.equal(instance:compact(0), 0)

    assert(instance:compile('page', html, 'x-', {}))
    assert.equal(instance:retained(), held)

    local ok, err = pcall(instance.compact, instance, -1)
    assert.is_false(ok)
    assert.match(err, 'size must be non-negative')
end

function testcase.compact_from_a_finalizer_changes_nothing_while_compiling()
    local ok, unchanged, changed, intact = run([[
        local instance = require('reflow.compile')()
        local html = string.rep('<p x-text="$.a">x</p>', 100)
        -- Leave chunks that the compiles below do not use, which compact
        -- would drop.
        assert(instance:compile('page', string.rep('<p>', 4000), 'x-', {}))
        local unchanged, changed, running = 0, 0, false
        local garbage

        -- Every finalizer leaves garbage for the next collection, so that
        -- finalizers keep running until the compile ends.
        local function finalize()
            if not running or unchanged + changed > 0 then
                return
            end
            garbage()
            -- only a compile in progress refuses another one
            if instance:compile('inner', '', 'x-', {}) then
                return
            end
            local held = instance:retained()
            if instance:compact(0) == held then
                unchanged = unchanged + 1
            else
                changed = changed + 1
            end
        end
        function garbage()
            if newproxy then
                getmetatable(newproxy(true)).__gc = finalize
            else
                setmetatable({}, {__gc = finalize})
            end
        end

        collectgarbage('setpause', 0)
        collectgarbage('setstepmul', 10000)
        local intact = true
        for _ = 1, 100 do
            collectgarbage('stop')
            for _ = 1, 50 do
                garbage()
            end
            running = true
            collectgarbage('restart')
            local ir = instance:compile('page', html, 'x-', {})
            running = false
            intact = intact and ir ~= nil and
                         #ir:to_table().root.children == 100
            if unchanged + changed > 0 then
                break
            end
        end
        return unchanged, changed, intact
    ]])
    assert.is_true(ok, unchanged)
    assert.greater(unchanged, 0)
    assert.equal(changed, 0)
    assert.is_true(intact)
end

function testcase.compiler_is_usable_after_running_out_of_memory_anywhere()
    local source = [[
        local renew = ...
        local memlimit = require('memlimit')
        local new = require('reflow.compile')
        local instance = new()
        local names, limit = {}, 0
        local html = '<div x-data="a: [1, 2, 3]"><p x-if="$.a" x-text="$.a">' ..
                         'x</p></div>' ..
                         string.rep('<p x-text="$.b">y</p>', 40)
        local failures = 0

        local function limited()
            memlimit.maxsize(limit)
            return instance:compile('page', html, 'x-', names)
        end

        -- The first limits fail while the pools are created, and the later ones
        -- inside the compile.  A failure must not leave the session in use.
        for extra = 0, 2 * 1024 * 1024, 64 do
            if renew then
                instance = new()
            end
            collectgarbage('collect')
            limit = math.max(memlimit.used(), memlimit.minsize()) + extra
            local called, result = pcall(limited)
            memlimit.maxsize(0)

            local retry, err = instance:compile('retry', '<p>ok</p>', 'x-',
                                                names)
            if not retry then
                return failures, extra .. ': ' .. tostring(err)
            elseif called and result then
                return failures
            end
            failures = failures + 1
        end
        return failures, 'the compile never succeeded'
    ]]

    -- With one compiler the pools stay, and with a new one for every limit
    -- their creation and first release fail too.
    for _, renew in ipairs({
        'false',
        'true',
    }) do
        local ok, failures, message = run((source:gsub('%.%.%.', renew, 1)))
        assert.is_true(ok, failures)
        assert.is_nil(message)
        assert.greater(failures, 0)
    end
end

function testcase.result_pool_oom_returns_no_ir_and_allows_a_later_compile()
    local ok, failed, recovered = run([[
        local memlimit = require('memlimit')
        local errorlib = require('error')
        local errors = require('reflow.error')
        local compiler = require('reflow.compile')()
        local function compile(...)
            return compiler:compile(...)
        end
        local html = string.rep('x', 1024 * 1024)
        local failed = false

        -- Raise the limit until the compile succeeds; on the way, the result
        -- pool runs out of memory for the text.  With less memory the tokenizer
        -- fails first, and may leave too little to create an error value.
        for extra = 64 * 1024, 8 * 1024 * 1024, 64 * 1024 do
            collectgarbage('collect')
            local used = memlimit.used()
            memlimit.maxsize(math.max(used, memlimit.minsize()) + extra)
            local called, result, err = pcall(compile, 'oom', html, 'x-', {})
            memlimit.maxsize(0)
            if called and result then
                break
            elseif called and
                tostring(err):find('out of memory while building', 1, true) then
                assert(result == nil)
                assert(errorlib.typeof(err) == errors.ECOMPILE)
                failed = true
            end
        end
        collectgarbage('collect')
        collectgarbage('collect')

        local retry = compile('retry', '<p>ok</p>', 'x-', {})
        return failed, type(retry) == 'userdata' and
                   getmetatable(retry) == 'reflow.ir'
    ]])
    assert.is_true(ok, failed)
    assert.is_true(failed)
    assert.is_true(recovered)
end

function testcase.x_data_pool_oom_returns_no_ir_and_allows_a_later_compile()
    local ok, attributed, recovered = run([[
        local memlimit = require('memlimit')
        local errorlib = require('error')
        local errors = require('reflow.error')
        local compiler = require('reflow.compile')()
        local function compile(...)
            return compiler:compile(...)
        end
        local html = '<div x-data="scope: [' .. string.rep('null,', 8192) ..
                         'null]"></div>'
        local attributed = false

        -- Raise the limit until the compile succeeds; on the way, x-data runs
        -- out of memory while it is parsed.
        for extra = 64 * 1024, 8 * 1024 * 1024, 32 * 1024 do
            collectgarbage('collect')
            local used = memlimit.used()
            memlimit.maxsize(math.max(used, memlimit.minsize()) + extra)
            local called, result, err = pcall(compile, 'x-data-oom', html,
                                              'x-', {})
            memlimit.maxsize(0)
            if called and result then
                break
            elseif called and err.meta.attribute == 'x-data' then
                assert(result == nil)
                assert(errorlib.typeof(err) == errors.ECOMPILE)
                attributed = true
            end
        end
        collectgarbage('collect')
        collectgarbage('collect')

        local retry = compile('x-data-retry', '<p>ok</p>', 'x-', {})
        return attributed, type(retry) == 'userdata' and
                   getmetatable(retry) == 'reflow.ir'
    ]])
    assert.is_true(ok, attributed)
    assert.is_true(attributed)
    assert.is_true(recovered)
end
local function element(node, tag_name)
    assert.equal(node.type, 'element')
    assert.equal(node.tag_name, tag_name)
    return node
end

-- Lua 5.3 and later keep the IR double as a float subtype, so numbers are
-- compared by value instead of through a table comparison.
local function assert_number_value(node, expected)
    assert.equal(node.type, 'number')
    assert.is_true(node.value == expected)
end

local function start_tag_range(html, start_tag, init)
    local first, last = string.find(html, start_tag, init or 1, true)
    assert.not_nil(first, start_tag)
    return first - 1, last
end

function testcase.ir_to_table_maps_name_source_and_root()
    local html = '<main>hello</main>'
    local ir = compile_ok('page', html)
    local tree = ir:to_table()

    assert.equal(tree.name, 'page')
    assert.equal(tree.html, html)
    assert.equal(tree.root.type, 'root')
    assert.equal(#tree.root.children, 1)
    local main = element(tree.root.children[1], 'main')
    assert.equal(main.source_start, 0)
    assert.equal(main.source_end, 6)
    assert.equal(#main.attrs, 0)
    assert.is_nil(main.directives)
    assert.equal(#main.children, 1)
    assert.equal(main.children[1].type, 'text')
    assert.equal(main.children[1].text, 'hello')
end

function testcase.ir_to_table_returns_a_new_table_without_changing_the_ir()
    local ir = compile_ok('page', '<main id="a">hello</main>')
    local first = ir:to_table()
    local second = ir:to_table()

    assert.not_rawequal(first, second)
    assert.not_rawequal(first.root, second.root)
    assert.equal(first, second)

    first.root.children[1].tag_name = 'changed'
    assert.equal(ir:to_table(), second)
end

function testcase.ir_to_table_rejects_values_other_than_reflow_ir()
    local ir = compile_ok('page', '<p>ok</p>')
    local to_table = ir.to_table

    assert.equal(type(to_table), 'function')
    for _, value in ipairs({
        false,
        1,
        'reflow.ir',
        {},
        newproxy and newproxy() or io.stdout,
    }) do
        local ok = pcall(to_table, value)
        assert.is_false(ok)
    end
    assert.equal(getmetatable(ir), 'reflow.ir')
end

function testcase.ir_keeps_attribute_order_duplicates_and_empty_values()
    local html = '<DIV ID="first" id=second disabled data-x="">body</DIV>'
    local tree = compile_ok('attrs', html):to_table()
    local div = element(tree.root.children[1], 'div')
    local start, stop = start_tag_range(html,
                                        '<DIV ID="first" id=second disabled data-x="">')

    assert.equal(div.source_start, start)
    assert.equal(div.source_end, stop)
    assert.equal(div.attrs, {
        {
            name = 'id',
            value = 'first',
        },
        {
            name = 'id',
            value = 'second',
        },
        {
            name = 'disabled',
            value = '',
        },
        {
            name = 'data-x',
            value = '',
        },
    })
end

function testcase.ir_keeps_node_order_text_comments_and_byte_ranges()
    local html =
        '<main><!-- note --><p>日本語🙂</p>a &amp; b<br>tail</main>'
    local tree = compile_ok('nodes', html):to_table()
    local main = element(tree.root.children[1], 'main')
    local p_start, p_stop = start_tag_range(html, '<p>')
    local br_start, br_stop = start_tag_range(html, '<br>')

    assert.equal(main.source_start, 0)
    assert.equal(main.source_end, 6)
    assert.equal(#main.children, 5)
    assert.equal(main.children[1], {
        type = 'comment',
        text = ' note ',
    })
    local p = element(main.children[2], 'p')
    assert.equal(p.source_start, p_start)
    assert.equal(p.source_end, p_stop)
    assert.equal(p.children, {
        {
            type = 'text',
            text = '日本語🙂',
        },
    })
    assert.equal(main.children[3], {
        type = 'text',
        text = 'a &amp; b',
    })
    local br = element(main.children[4], 'br')
    assert.equal(br.source_start, br_start)
    assert.equal(br.source_end, br_stop)
    assert.equal(#br.children, 0)
    assert.equal(main.children[5], {
        type = 'text',
        text = 'tail',
    })
end

function testcase.ir_keeps_lenient_closing_and_raw_text_structure()
    local tree = compile_ok('lenient',
                            '<main><p>implicitly closed</main></orphan>' ..
                                '<section>kept'):to_table()
    assert.equal(#tree.root.children, 2)
    local main = element(tree.root.children[1], 'main')
    local p = element(main.children[1], 'p')
    assert.equal(p.children[1].text, 'implicitly closed')
    local section = element(tree.root.children[2], 'section')
    assert.equal(section.children[1].text, 'kept')

    local script = '<script>const html = "<div x-unknown>";</script>'
    tree = compile_ok('raw-text', script):to_table()
    local node = element(tree.root.children[1], 'script')
    assert.equal(node.children, {
        {
            type = 'text',
            text = 'const html = "<div x-unknown>";',
        },
    })

    tree = compile_ok('nul', '<p>a\0b</p>'):to_table()
    assert.equal(tree.root.children[1].children, {
        {
            type = 'text',
            text = 'a\0b',
        },
    })

    tree = compile_ok('empty', ''):to_table()
    assert.equal(tree.root.children, {})
end

function testcase.ir_maps_x_data_values_with_types_order_and_duplicates()
    local html =
        '<div x-data="a: \'v\', b: { k: [1, true, null] }, a: -1.5, ' ..
            'n: NaN, e: {}, l: []" id="d"></div>'
    local tree = compile_ok('x-data', html):to_table()
    local div = element(tree.root.children[1], 'div')
    local data = div.directives.data

    assert.equal(div.attrs, {
        {
            name = 'id',
            value = 'd',
        },
    })
    assert.equal(data.type, 'object')
    assert.equal(#data.members, 6)
    assert.equal(data.members[1], {
        key = 'a',
        value = {
            type = 'string',
            value = 'v',
        },
    })
    assert.equal(data.members[2].key, 'b')
    local object = data.members[2].value
    assert.equal(object.type, 'object')
    assert.equal(#object.members, 1)
    assert.equal(object.members[1].key, 'k')
    local array = object.members[1].value
    assert.equal(array.type, 'array')
    assert.equal(#array.items, 3)
    assert_number_value(array.items[1], 1)
    assert.equal(array.items[2], {
        type = 'boolean',
        value = true,
    })
    assert.equal(array.items[3], {
        type = 'null',
    })
    assert.equal(data.members[3], {
        key = 'a',
        value = {
            type = 'number',
            value = -1.5,
        },
    })
    local nan = data.members[4].value.value
    assert.equal(data.members[4].key, 'n')
    assert.is_true(nan ~= nan)
    assert.equal(data.members[5], {
        key = 'e',
        value = {
            type = 'object',
            members = {},
        },
    })
    assert.equal(data.members[6], {
        key = 'l',
        value = {
            type = 'array',
            items = {},
        },
    })

    tree = compile_ok('empty-x-data', '<div x-data></div>'):to_table()
    assert.equal(tree.root.children[1].directives.data, {
        type = 'object',
        members = {},
    })
end

function testcase.ir_to_table_converts_deep_and_wide_trees_without_c_recursion()
    local depth = 2000
    local tree = compile_ok('deep', string.rep('<i>', depth) .. 'leaf' ..
                                string.rep('</i>', depth)):to_table()
    local node = tree.root
    for _ = 1, depth do
        assert.equal(#node.children, 1)
        node = element(node.children[1], 'i')
    end
    assert.equal(node.children[1].text, 'leaf')

    tree = compile_ok('deep-x-data',
                      '<div x-data="v: ' .. string.rep('[', depth) .. '0' ..
                          string.rep(']', depth) .. '"></div>'):to_table()
    local value = tree.root.children[1].directives.data.members[1].value
    for _ = 1, depth do
        assert.equal(value.type, 'array')
        assert.equal(#value.items, 1)
        value = value.items[1]
    end
    assert_number_value(value, 0)

    local count = 5000
    tree = compile_ok('wide', string.rep('<b></b>', count)):to_table()
    assert.equal(#tree.root.children, count)
    assert.equal(tree.root.children[count].source_start, (count - 1) * 7)
end

function testcase.ir_to_table_reads_owned_source_after_inputs_are_collected()
    local ir
    do
        ir = compile_ok(table.concat({
            'owned',
            '-name',
        }), table.concat({
            '<article>',
            'owned html',
            '</article>',
        }))
    end
    collectgarbage('collect')
    collectgarbage('collect')
    local tree = ir:to_table()
    assert.equal(tree.name, 'owned-name')
    assert.equal(tree.html, '<article>owned html</article>')
    assert.equal(element(tree.root.children[1], 'article').children[1].text,
                 'owned html')
end
