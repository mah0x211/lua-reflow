/*
 * Copyright (C) 2026 Masatoshi Fukunaga
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <lauxlib.h>
#include <lua.h>

#include "compat.h"
#include "directive_parse.h"
#include "dom_index.h"
#include "error.h"
#include "html.h"
#include "ir.h"
#include "ir_internal.h"
#include "ir_lua.h"
#include "pool.h"
#include "snippet.h"
#include "structure.h"

#define COMPILE_OPERATION    "reflow.compile"
#define COMPILE_METATABLE    "reflow.compile"
/* The slots of the owner table of a compiler that keep its pools. */
#define COMPILE_SCRATCH_SLOT 1
#define COMPILE_LEXBOR_SLOT  2

/* An instance of the compiler.  It keeps the pools that hold the work memory
 * of its compilations, so that a compilation does not create them, and
 * empties them with pool_reset after each use.  scratch serves one directive
 * at a time; lexbor serves the HTML tokenizer, whose memory stays in use
 * while the directives are parsed. */
typedef struct {
    pool_t *scratch;
    pool_t *lexbor;
} compiler_t;

typedef struct compile_ctx_t {
    lua_State *L;
    ir_t *ir;
    pool_t *scratch;
    ir_node_t *current_parent;
    ir_element_t *pending_element;
    const char *prefix;
    size_t prefix_len;
    const directive_helper_name_t *helpers;
    size_t helper_count;
    /* The first x-break / x-break-if outside x-for / x-each in source order.
     * It is reported once the whole document has been finalized, so that
     * every other compile error takes precedence, as in the JavaScript
     * version. */
    const ir_element_t *misplaced_break;
    int structured_failure;
} compile_ctx_t;

static void push_error_meta(lua_State *L, const char *template_name,
                            size_t template_name_len, const char *attribute,
                            size_t attribute_len)
{
    lua_createtable(L, 0, attribute == NULL ? 1 : 2);
    if (template_name != NULL) {
        lua_pushlstring(L, template_name, template_name_len);
        lua_setfield(L, -2, "template_name");
    }
    if (attribute != NULL) {
        lua_pushlstring(L, attribute, attribute_len);
        lua_setfield(L, -2, "attribute");
    }
}

static void push_compile_error(lua_State *L, const char *message,
                               const char *template_name,
                               size_t template_name_len, const char *attribute,
                               size_t attribute_len)
{
    int meta_idx = 0;

    if (template_name != NULL || attribute != NULL) {
        push_error_meta(L, template_name, template_name_len, attribute,
                        attribute_len);
        meta_idx = lua_gettop(L);
    }
    reflow_error_push_compile(L, COMPILE_OPERATION, message, 0, meta_idx);
    if (meta_idx != 0) {
        lua_remove(L, meta_idx);
    }
}

static int return_compile_error(lua_State *L, int owner_idx,
                                const char *message, const char *template_name,
                                size_t template_name_len, const char *attribute,
                                size_t attribute_len)
{
    if (owner_idx != 0) {
        lua_remove(L, owner_idx);
    }
    lua_pushnil(L);
    push_compile_error(L, message, template_name, template_name_len, attribute,
                       attribute_len);
    return 2;
}

static int return_existing_error(lua_State *L, int owner_idx)
{
    lua_remove(L, owner_idx);
    lua_pushnil(L);
    lua_insert(L, -2);
    return 2;
}

static void compile_raise(compile_ctx_t *ctx, const char *message,
                          const char *attribute, size_t attribute_len)
{
    push_compile_error(ctx->L, message, ctx->ir->name.data, ctx->ir->name.len,
                       attribute, attribute_len);
    ctx->structured_failure = 1;
    (void)lua_error(ctx->L);
}

static void push_element_error_meta(compile_ctx_t *ctx,
                                    const ir_element_t *element,
                                    const char *attribute, size_t attribute_len)
{
    lua_State *L                      = ctx->L;
    reflow_source_location_t location = reflow_source_location(
        ctx->ir->html.data, ctx->ir->html.len, element->source_start);

    lua_createtable(L, 0, 6);
    lua_pushlstring(L, ctx->ir->name.data, ctx->ir->name.len);
    lua_setfield(L, -2, "template_name");
    if (attribute != NULL) {
        lua_pushlstring(L, attribute, attribute_len);
        lua_setfield(L, -2, "attribute");
    }
    lua_pushinteger(L, (lua_Integer)location.line);
    lua_setfield(L, -2, "line");
    lua_pushinteger(L, (lua_Integer)location.column);
    lua_setfield(L, -2, "column");
    reflow_snippet_push(L, ctx->ir->html.data, ctx->ir->html.len,
                        element->source_start, element->source_end, 2);
    lua_setfield(L, -2, "snippet");
    reflow_open_tag_push(L, element);
    lua_setfield(L, -2, "element");
}

/* Push { source, byte, char } locating an error inside an expression or a
 * directive value. Both positions are 1-based: byte suits string.sub and
 * char counts code points. */
static void push_expression_location(lua_State *L,
                                     const directive_parse_error_t *error)
{
    size_t characters = 0;
    size_t i          = 0;

    for (i = 0; i < error->expression_pos && i < error->expression_len; i++) {
        if (((unsigned char)error->expression[i] & 0xc0) != 0x80) {
            characters++;
        }
    }
    lua_createtable(L, 0, 3);
    lua_pushlstring(L, error->expression, error->expression_len);
    lua_setfield(L, -2, "source");
    lua_pushinteger(L, (lua_Integer)error->expression_pos + 1);
    lua_setfield(L, -2, "byte");
    lua_pushinteger(L, (lua_Integer)characters + 1);
    lua_setfield(L, -2, "char");
}

static void compile_raise_directive_error(compile_ctx_t *ctx,
                                          const char *attribute,
                                          size_t attribute_len,
                                          const directive_parse_error_t *error)
{
    lua_State *L       = ctx->L;
    int cause_meta_idx = 0;
    int cause_idx      = 0;
    int meta_idx       = 0;

    /* A pushed message stays at its stack slot until lua_error() unwinds,
     * so error->message remains valid while the error object is built. */
    if (error->cause != NULL) {
        lua_createtable(L, 0, 1);
        lua_pushinteger(L, (lua_Integer)error->position);
        lua_setfield(L, -2, "position");
        cause_meta_idx = lua_gettop(L);
        reflow_error_push(L, COMPILE_OPERATION, error->cause, 0,
                          cause_meta_idx);
        lua_remove(L, cause_meta_idx);
        cause_idx = lua_gettop(L);
    }
    push_element_error_meta(ctx, ctx->pending_element, attribute,
                            attribute_len);
    meta_idx = lua_gettop(L);
    if (error->expression != NULL) {
        push_expression_location(L, error);
        lua_setfield(L, meta_idx, "expression");
    }
    reflow_error_push_compile(L, COMPILE_OPERATION, error->message, cause_idx,
                              meta_idx);
    lua_remove(L, meta_idx);
    if (cause_idx != 0) {
        lua_remove(L, cause_idx);
    }
    ctx->structured_failure = 1;
    (void)lua_error(L);
}

static void compile_raise_ir_error(compile_ctx_t *ctx)
{
    if (errno == ENOMEM) {
        compile_raise(
            ctx, "out of memory while building the intermediate representation",
            NULL, 0);
    } else {
        compile_raise(ctx, "failed to build the intermediate representation",
                      NULL, 0);
    }
}

static void on_element_begin(void *data, const char *name, size_t name_len,
                             size_t source_start, size_t source_end)
{
    compile_ctx_t *ctx = (compile_ctx_t *)data;

    if (ctx->pending_element != NULL) {
        compile_raise(ctx, "received an overlapping HTML start tag", NULL, 0);
    }
    ctx->pending_element =
        ir_new_element(ctx->ir, name, name_len, source_start, source_end);
    if (ctx->pending_element == NULL) {
        compile_raise_ir_error(ctx);
    }
}

static void on_attribute(void *data, const char *name, size_t name_len,
                         const char *value, size_t value_len)
{
    compile_ctx_t *ctx = (compile_ctx_t *)data;

    if (ctx->pending_element == NULL) {
        compile_raise(ctx, "received an HTML attribute without a start tag",
                      NULL, 0);
        return;
    }
    if (name_len >= ctx->prefix_len &&
        memcmp(name, ctx->prefix, ctx->prefix_len) == 0) {
        directive_parse_error_t error   = {0};
        const char *suffix              = name + ctx->prefix_len;
        size_t suffix_len               = name_len - ctx->prefix_len;
        directive_parse_ctx_t parse_ctx = {
            .L             = ctx->L,
            .ir            = ctx->ir,
            .scratch       = ctx->scratch,
            .element       = ctx->pending_element,
            .attribute     = name,
            .attribute_len = name_len,
            .helpers       = ctx->helpers,
            .helper_count  = ctx->helper_count,
        };
        int status = directive_parse_attribute(&parse_ctx, suffix, suffix_len,
                                               value, value_len, &error);

        if (status == 0) {
            return;
        } else if (status < 0) {
            if (error.message == NULL) {
                error.message = "failed to parse directive attribute";
            }
            if (errno == ENOMEM) {
                compile_raise(ctx, error.message, name, name_len);
            }
            compile_raise_directive_error(ctx, name, name_len, &error);
        }
        lua_pushliteral(ctx->L, "unknown directive \"");
        lua_pushlstring(ctx->L, name, name_len);
        lua_pushliteral(ctx->L, "\"");
        lua_concat(ctx->L, 3);
        error.message = lua_tostring(ctx->L, -1);
        compile_raise_directive_error(ctx, name, name_len, &error);
    }
    if (ir_append_attr(ctx->pending_element, name, name_len, value,
                       value_len) != 0) {
        compile_raise_ir_error(ctx);
    }
}

/* Report whether node or one of its ancestors carries x-for or x-each. */
static int inside_loop(ir_node_t *node)
{
    for (; node != NULL && node->type == IR_ELEMENT;
         node = ir_node_parent(node)) {
        const ir_element_t *element = (const ir_element_t *)node;

        if (ir_element_has_for(element) || ir_element_has_each(element)) {
            return 1;
        }
    }
    return 0;
}

static void on_start_tag_end(void *data, int is_void_element)
{
    compile_ctx_t *ctx    = (compile_ctx_t *)data;
    ir_element_t *element = ctx->pending_element;

    if (element == NULL) {
        compile_raise(ctx, "received an incomplete HTML start tag", NULL, 0);
        return;
    }
    {
        directive_parse_error_t error   = {0};
        directive_parse_ctx_t parse_ctx = {
            .L       = ctx->L,
            .ir      = ctx->ir,
            .scratch = ctx->scratch,
            .element = element,
        };

        if (directive_validate_element(&parse_ctx, &error) != 0) {
            compile_raise_directive_error(ctx, NULL, 0, &error);
        }
    }
    if (ir_element_has_break(element) || ir_element_has_break_if(element)) {
        if (ir_element_is_control_only(element) &&
            ir_set_invisible_marker(element) != 0) {
            compile_raise_ir_error(ctx);
        }
        if (ctx->misplaced_break == NULL && !inside_loop(ctx->current_parent)) {
            ctx->misplaced_break = element;
        }
    }
    if (ir_append_child(ctx->current_parent, &element->node) != 0) {
        compile_raise_ir_error(ctx);
    }
    ctx->pending_element = NULL;
    if (!is_void_element) {
        ctx->current_parent = &element->node;
    }
}

/* Raise a compile error located at an element, for checks that run after
 * the element and its siblings have been parsed. */
static void compile_raise_element_error(compile_ctx_t *ctx,
                                        const ir_element_t *element,
                                        const char *message)
{
    lua_State *L = ctx->L;
    int meta_idx = 0;

    push_element_error_meta(ctx, element, NULL, 0);
    meta_idx = lua_gettop(L);
    reflow_error_push_compile(L, COMPILE_OPERATION, message, 0, meta_idx);
    lua_remove(L, meta_idx);
    ctx->structured_failure = 1;
    (void)lua_error(L);
}

static void close_children(compile_ctx_t *ctx, ir_node_t *parent)
{
    structure_error_t error = {0};

    if (structure_close_children(ctx->ir, parent, &error) != 0) {
        if (errno == EINVAL && error.message != NULL) {
            const char *message = error.message;

            if (error.found != STRUCTURE_FOUND_NONE) {
                luaL_Buffer buffer;

                luaL_buffinit(ctx->L, &buffer);
                luaL_addstring(&buffer, error.message);
                if (error.found == STRUCTURE_FOUND_TEXT) {
                    luaL_addstring(&buffer, " (found text \"");
                    luaL_addlstring(&buffer, error.text, error.text_len);
                    luaL_addstring(&buffer, "\")");
                } else {
                    luaL_addstring(&buffer, " (found chain)");
                }
                luaL_pushresult(&buffer);
                message = lua_tostring(ctx->L, -1);
            }
            compile_raise_element_error(ctx, error.element, message);
        }
        compile_raise_ir_error(ctx);
    }
}

static void on_element_end(void *data)
{
    compile_ctx_t *ctx = (compile_ctx_t *)data;
    ir_node_t *parent  = NULL;

    if (ctx->current_parent == NULL ||
        ctx->current_parent->type != IR_ELEMENT) {
        compile_raise(ctx, "received an unmatched HTML element end", NULL, 0);
        return;
    }
    parent = ir_node_parent(ctx->current_parent);
    if (parent == NULL) {
        compile_raise(ctx, "lost the parent of an HTML element", NULL, 0);
        return;
    }
    close_children(ctx, ctx->current_parent);
    ctx->current_parent = parent;
}

/* Elements still open at the end of the document are treated as closed
 * there, innermost first, so their children are finalized and checked like
 * those of closed elements. The root is finalized last. */
static void on_document_end(void *data)
{
    compile_ctx_t *ctx = (compile_ctx_t *)data;

    while (ctx->current_parent != NULL &&
           ctx->current_parent->type == IR_ELEMENT) {
        ir_node_t *parent = ir_node_parent(ctx->current_parent);

        if (parent == NULL) {
            compile_raise(ctx, "lost the parent of an HTML element", NULL, 0);
            return;
        }
        close_children(ctx, ctx->current_parent);
        ctx->current_parent = parent;
    }
    if (ctx->current_parent != NULL) {
        close_children(ctx, ctx->current_parent);
    }
    if (ctx->misplaced_break != NULL) {
        compile_raise_element_error(
            ctx, ctx->misplaced_break,
            "x-break / x-break-if outside of x-for or x-each");
    }
    if (dom_index_build(ctx->ir, ctx->scratch) != 0) {
        compile_raise_ir_error(ctx);
    }
}

static void on_text(void *data, const char *text, size_t text_len)
{
    compile_ctx_t *ctx = (compile_ctx_t *)data;
    ir_text_t *node    = ir_new_text(ctx->ir, text, text_len);

    if (node == NULL ||
        ir_append_child(ctx->current_parent, &node->node) != 0) {
        compile_raise_ir_error(ctx);
    }
}

static void on_comment(void *data, const char *text, size_t text_len)
{
    compile_ctx_t *ctx = (compile_ctx_t *)data;
    ir_comment_t *node = ir_new_comment(ctx->ir, text, text_len);

    if (node == NULL ||
        ir_append_child(ctx->current_parent, &node->node) != 0) {
        compile_raise_ir_error(ctx);
    }
}

/* Borrow the helper names from the table at idx into an array that
 * release_helper_names frees. The table stays referenced by the caller for the
 * whole compilation, so the borrowed strings remain valid. */
static int collect_helper_names(lua_State *L, int idx, ir_t *ir,
                                directive_helper_name_t **helpers,
                                size_t *count)
{
    size_t n = 0;

    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        n++;
        lua_pop(L, 1);
    }
    *helpers = NULL;
    *count   = 0;
    if (n == 0) {
        return 0;
    }
    if (n > SIZE_MAX / sizeof(**helpers)) {
        errno = ENOMEM;
        return -1;
    }
    *helpers = (directive_helper_name_t *)arena_large_alloc(
        ir_arena(ir), n * sizeof(**helpers));
    if (*helpers == NULL) {
        return -1;
    }
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        directive_helper_name_t *helper = &(*helpers)[*count];

        helper->name = lua_tolstring(L, -2, &helper->len);
        (*count)++;
        lua_pop(L, 1);
    }
    return 0;
}

static void release_helper_names(ir_t *ir, directive_helper_name_t *helpers)
{
    int errnum = errno;

    if (helpers != NULL) {
        arena_large_free(ir_arena(ir), helpers);
    }
    errno = errnum;
}

static int helper_names_are_valid(lua_State *L, int idx)
{
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) {
            lua_pop(L, 2);
            return 0;
        }
        lua_pop(L, 1);
    }
    return 1;
}

/* Create the pool kept in slot of the owner table of the compiler at
 * compiler_idx unless it exists. */
static int ensure_pool(lua_State *L, int compiler_idx, int slot, pool_t **pool)
{
    if (*pool != NULL) {
        return 0;
    }
    reflow_getuservalue(L, compiler_idx);
    *pool = pool_new(L, 0);
    if (*pool == NULL) {
        lua_pop(L, 1);
        return -1;
    }
    lua_rawseti(L, -2, slot);
    lua_pop(L, 1);
    return 0;
}

/* compiler:compile(name, html, prefix, helper_names).  The arguments are
 * moved down by one, and the compiler to slot 5. */
static int compile_lua(lua_State *L)
{
    compiler_t *compiler =
        (compiler_t *)luaL_checkudata(L, 1, COMPILE_METATABLE);
    const char *name                 = NULL;
    const char *prefix               = NULL;
    size_t name_len                  = 0;
    size_t prefix_len                = 0;
    ir_t *ir                         = NULL;
    ir_root_t *root                  = NULL;
    int owner_idx                    = 0;
    int status                       = LUA_OK;
    directive_helper_name_t *helpers = NULL;
    size_t helper_count              = 0;
    compile_ctx_t ctx                = {0};
    reflow_html_handler_t handler    = {0};

    lua_settop(L, 5);
    lua_pushvalue(L, 1);
    lua_remove(L, 1);

    if (lua_type(L, 1) != LUA_TSTRING) {
        return return_compile_error(L, 0, "name must be a non-empty string",
                                    NULL, 0, NULL, 0);
    }
    name = lua_tolstring(L, 1, &name_len);
    if (name_len == 0) {
        return return_compile_error(L, 0, "name must be a non-empty string",
                                    name, name_len, NULL, 0);
    }
    if (lua_type(L, 2) != LUA_TSTRING) {
        return return_compile_error(L, 0, "html must be a string", name,
                                    name_len, NULL, 0);
    }
    if (lua_type(L, 3) != LUA_TSTRING) {
        return return_compile_error(L, 0, "prefix must be a string", name,
                                    name_len, NULL, 0);
    }
    if (lua_type(L, 4) != LUA_TTABLE) {
        return return_compile_error(L, 0, "helper_names must be a table", name,
                                    name_len, NULL, 0);
    }
    if (!helper_names_are_valid(L, 4)) {
        return return_compile_error(L, 0, "helper_names keys must be strings",
                                    name, name_len, NULL, 0);
    }
    /* A compilation runs no Lua code but finalizers, which could compile
     * again with the pools in use. */
    if (reflow_html_is_parsing(compiler->lexbor)) {
        return return_compile_error(L, 0, "compiler is already compiling", name,
                                    name_len, NULL, 0);
    }
    if (ensure_pool(L, 5, COMPILE_SCRATCH_SLOT, &compiler->scratch) != 0 ||
        ensure_pool(L, 5, COMPILE_LEXBOR_SLOT, &compiler->lexbor) != 0) {
        return return_compile_error(
            L, 0, "out of memory while creating the compiler work memory", name,
            name_len, NULL, 0);
    }

    prefix = lua_tolstring(L, 3, &prefix_len);
    ir     = ir_new(L);
    if (ir == NULL) {
        return return_compile_error(
            L, 0,
            "out of memory while creating the intermediate representation",
            name, name_len, NULL, 0);
    }
    owner_idx = lua_gettop(L);
    ir_set_source(L, owner_idx, ir, 1, 2);
    root = ir_new_root(ir);
    if (root == NULL) {
        return return_compile_error(
            L, owner_idx,
            errno == ENOMEM ?
                "out of memory while creating the intermediate representation "
                "root" :
                "failed to create the intermediate representation root",
            name, name_len, NULL, 0);
    }

    if (collect_helper_names(L, 4, ir, &helpers, &helper_count) != 0) {
        return return_compile_error(
            L, owner_idx, "out of memory while collecting helper names", name,
            name_len, NULL, 0);
    }

    ctx = (compile_ctx_t){
        .L              = L,
        .ir             = ir,
        .scratch        = compiler->scratch,
        .current_parent = &root->node,
        .prefix         = prefix,
        .prefix_len     = prefix_len,
        .helpers        = helpers,
        .helper_count   = helper_count,
    };
    handler = (reflow_html_handler_t){
        .ctx              = &ctx,
        .on_element_begin = on_element_begin,
        .on_attribute     = on_attribute,
        .on_start_tag_end = on_start_tag_end,
        .on_element_end   = on_element_end,
        .on_text          = on_text,
        .on_comment       = on_comment,
        .on_document_end  = on_document_end,
    };
    status = reflow_html_parse(L, compiler->lexbor, ir->html.data, ir->html.len,
                               &handler);
    /* A directive parser empties the scratch pool when it returns, but not
     * when a Lua error escaped from it. */
    pool_reset(compiler->scratch);
    release_helper_names(ir, helpers);
    if (status != LUA_OK) {
        if (ctx.structured_failure) {
            return return_existing_error(L, owner_idx);
        }
        lua_pop(L, 1);
        return return_compile_error(L, owner_idx,
                                    status == LUA_ERRMEM ?
                                        "out of memory while parsing HTML" :
                                        "failed to parse HTML",
                                    name, name_len, NULL, 0);
    }
    if (ctx.pending_element != NULL) {
        return return_compile_error(L, owner_idx,
                                    "HTML parsing ended inside a start tag",
                                    name, name_len, NULL, 0);
    }

    lua_settop(L, owner_idx);
    return 1;
}

static size_t retained_by(const pool_t *pool)
{
    return pool == NULL ? 0 : pool_retained(pool);
}

/* compiler:retained(): the memory the pools of the compiler hold. */
static int retained_lua(lua_State *L)
{
    compiler_t *compiler =
        (compiler_t *)luaL_checkudata(L, 1, COMPILE_METATABLE);

    lua_pushinteger(L, (lua_Integer)(retained_by(compiler->scratch) +
                                     retained_by(compiler->lexbor)));
    return 1;
}

/* compiler:compact(size): drop the chunks the pools do not use while the
 * memory they hold exceeds size.  The pools are left as is while they serve a
 * compilation, which a finalizer could interrupt.  Returns the memory held
 * afterwards. */
static int compact_lua(lua_State *L)
{
    compiler_t *compiler =
        (compiler_t *)luaL_checkudata(L, 1, COMPILE_METATABLE);
    lua_Integer limit = luaL_checkinteger(L, 2);
    size_t size       = 0;
    size_t scratch    = retained_by(compiler->scratch);
    size_t lexbor     = retained_by(compiler->lexbor);

    if (limit < 0) {
        return luaL_argerror(L, 2, "size must be non-negative");
    }
    size = (size_t)limit;
    if (compiler->lexbor != NULL && !reflow_html_is_parsing(compiler->lexbor)) {
        lexbor =
            pool_compact(compiler->lexbor, size > scratch ? size - scratch : 0);
        scratch =
            pool_compact(compiler->scratch, size > lexbor ? size - lexbor : 0);
    }
    lua_pushinteger(L, (lua_Integer)(scratch + lexbor));
    return 1;
}

static int compiler_gc_lua(lua_State *L)
{
    compiler_t *compiler = (compiler_t *)lua_touserdata(L, 1);

    if (compiler != NULL) {
        pool_delete(L, compiler->scratch);
        pool_delete(L, compiler->lexbor);
        compiler->scratch = compiler->lexbor = NULL;
    }
    return 0;
}

/* require('reflow.compile')(): a compiler whose compilations reuse their
 * work memory. */
static int new_lua(lua_State *L)
{
    compiler_t *compiler = NULL;

    lua_settop(L, 0);
    compiler  = (compiler_t *)lua_newuserdata(L, sizeof(*compiler));
    *compiler = (compiler_t){0};
    lua_createtable(L, COMPILE_LEXBOR_SLOT, 0);
    reflow_setuservalue(L, 1);
    luaL_getmetatable(L, COMPILE_METATABLE);
    lua_setmetatable(L, 1);
    return 1;
}

LUALIB_API int luaopen_reflow_compile(lua_State *L)
{
    struct luaL_Reg methods[] = {
        {"compile",  compile_lua },
        {"compact",  compact_lua },
        {"retained", retained_lua},
        {NULL,       NULL        },
    };
    reflow_error_require(L, "reflow.error");
    lua_pop(L, 1);
    ir_init_metatable(L);
    ir_lua_init(L);
    /* Set every field also when the metatable exists: a load that ran out of
     * memory may have left it without some of them. */
    luaL_newmetatable(L, COMPILE_METATABLE);
    lua_pushcfunction(L, compiler_gc_lua);
    lua_setfield(L, -2, "__gc");
    lua_pushliteral(L, COMPILE_METATABLE);
    lua_setfield(L, -2, "__metatable");
    luaL_newlib(L, methods);
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);
    lua_pushcfunction(L, new_lua);
    return 1;
}
