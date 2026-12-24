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

#include <limits.h>
#include <stdint.h>
#include <string.h>

#include <lauxlib.h>
#include <lua.h>

#include "expr.h"
#include "ir.h"
#include "ir_internal.h"
#include "ir_lua.h"
#include "value.h"

#define IR_LUA_INITIAL_FRAMES 16

/* A frame walks either a child list (next) or the branches of a chain or an
 * x-match element. */
typedef struct ir_lua_node_frame_t {
    const ir_node_t *next;
    const ir_branch_t *branch;
    size_t count;
} ir_lua_node_frame_t;

enum {
    NODE_LEAF     = 0,
    NODE_CHILDREN = 1,
    NODE_BRANCHES = 2
};

typedef struct ir_lua_value_frame_t {
    const reflow_value_item_t *item;
    const reflow_value_member_t *member;
    size_t count;
} ir_lua_value_frame_t;

static int table_size_hint(size_t count)
{
    return count > (size_t)INT_MAX ? INT_MAX : (int)count;
}

/* Lua 5.1 and 5.2 take int table indexes; reject positions beyond INT_MAX
 * instead of truncating them. */
static int checked_index(lua_State *L, size_t position)
{
    if (position > (size_t)INT_MAX) {
        return luaL_error(L, "intermediate representation is too large");
    }
    return (int)position;
}

static void push_string(lua_State *L, const char *data, size_t len)
{
    if (len == 0) {
        lua_pushliteral(L, "");
    } else {
        lua_pushlstring(L, data, len);
    }
}

static void set_string_field(lua_State *L, const char *key, const char *data,
                             size_t len)
{
    push_string(L, data, len);
    lua_setfield(L, -2, key);
}

static void set_size_field(lua_State *L, const char *key, size_t value)
{
    lua_pushinteger(L, (lua_Integer)value);
    lua_setfield(L, -2, key);
}

/* Replace the frame userdata at idx with one twice as large and return it.
 * Frames live in Lua-managed memory so that a Lua memory error during the
 * conversion leaves nothing to release. */
static void *grow_frames(lua_State *L, int idx, const void *frames,
                         size_t *capacity, size_t size)
{
    size_t next = *capacity * 2;
    void *grown = NULL;

    if (next < *capacity || next > SIZE_MAX / size) {
        (void)luaL_error(L, "intermediate representation is too deep");
        return NULL;
    }
    grown = lua_newuserdata(L, next * size);
    memcpy(grown, frames, *capacity * size);
    lua_replace(L, idx);
    *capacity = next;
    return grown;
}

/* Push the table for one value. For an array or object, also push its empty
 * items or members table on top and return 1 so the caller can fill it. */
static int push_value_shell(lua_State *L, const reflow_value_t *value)
{
    lua_createtable(L, 0, 2);
    switch (value->type) {
    case REFLOW_VALUE_UNDEFINED:
        lua_pushliteral(L, "undefined");
        lua_setfield(L, -2, "type");
        return 0;
    case REFLOW_VALUE_NULL:
        lua_pushliteral(L, "null");
        lua_setfield(L, -2, "type");
        return 0;
    case REFLOW_VALUE_BOOL:
        lua_pushliteral(L, "boolean");
        lua_setfield(L, -2, "type");
        lua_pushboolean(L, value->as.boolean);
        lua_setfield(L, -2, "value");
        return 0;
    case REFLOW_VALUE_NUMBER:
        lua_pushliteral(L, "number");
        lua_setfield(L, -2, "type");
        lua_pushnumber(L, (lua_Number)value->as.number);
        lua_setfield(L, -2, "value");
        return 0;
    case REFLOW_VALUE_STRING:
        lua_pushliteral(L, "string");
        lua_setfield(L, -2, "type");
        set_string_field(L, "value", value->as.string.data,
                         value->as.string.len);
        return 0;
    case REFLOW_VALUE_ARRAY:
        lua_pushliteral(L, "array");
        lua_setfield(L, -2, "type");
        lua_createtable(L, table_size_hint(value->as.array.count), 0);
        lua_pushvalue(L, -1);
        lua_setfield(L, -3, "items");
        return 1;
    case REFLOW_VALUE_OBJECT:
        lua_pushliteral(L, "object");
        lua_setfield(L, -2, "type");
        lua_createtable(L, table_size_hint(value->as.object.count), 0);
        lua_pushvalue(L, -1);
        lua_setfield(L, -3, "members");
        return 1;
    }
    return luaL_error(L, "unsupported static value type");
}

/* Push the table for a static value tree without C recursion. Each depth
 * keeps its items or members table in a work table and its cursor in a
 * frame. */
static void push_value(lua_State *L, const reflow_value_t *root)
{
    ir_lua_value_frame_t *frames = NULL;
    size_t capacity              = IR_LUA_INITIAL_FRAMES;
    size_t depth                 = 0;
    int frames_idx               = 0;
    int work_idx                 = 0;

    luaL_checkstack(L, 8, "converting a static value");
    frames =
        (ir_lua_value_frame_t *)lua_newuserdata(L, capacity * sizeof(*frames));
    frames_idx = lua_gettop(L);
    lua_newtable(L);
    work_idx = lua_gettop(L);

    if (push_value_shell(L, root)) {
        lua_rawseti(L, work_idx, 1);
        frames[0] = (ir_lua_value_frame_t){
            .item =
                root->type == REFLOW_VALUE_ARRAY ? root->as.array.head : NULL,
            .member =
                root->type == REFLOW_VALUE_OBJECT ? root->as.object.head : NULL,
        };
        depth = 1;
    }

    while (depth > 0) {
        ir_lua_value_frame_t *frame = &frames[depth - 1];
        const reflow_value_t *value = NULL;
        const char *key             = NULL;
        size_t key_len              = 0;
        int is_object               = frame->member != NULL;
        size_t index                = 0;

        if (frame->item != NULL) {
            value       = frame->item->value;
            frame->item = frame->item->next;
        } else if (frame->member != NULL) {
            value         = frame->member->value;
            key           = frame->member->key.data;
            key_len       = frame->member->key.len;
            frame->member = frame->member->next;
        } else {
            lua_pushnil(L);
            lua_rawseti(L, work_idx, checked_index(L, depth));
            depth--;
            continue;
        }
        index = ++frame->count;

        lua_rawgeti(L, work_idx, checked_index(L, depth));
        if (is_object) {
            lua_createtable(L, 0, 2);
            set_string_field(L, "key", key, key_len);
        }
        if (push_value_shell(L, value)) {
            if (depth == capacity) {
                frames = (ir_lua_value_frame_t *)grow_frames(
                    L, frames_idx, frames, &capacity, sizeof(*frames));
            }
            lua_rawseti(L, work_idx, checked_index(L, depth + 1));
            frames[depth] = (ir_lua_value_frame_t){
                .item   = value->type == REFLOW_VALUE_ARRAY ?
                              value->as.array.head :
                              NULL,
                .member = value->type == REFLOW_VALUE_OBJECT ?
                              value->as.object.head :
                              NULL,
            };
            depth++;
        }
        if (is_object) {
            lua_setfield(L, -2, "value");
        }
        lua_rawseti(L, -2, checked_index(L, index));
        lua_pop(L, 1);
    }

    lua_replace(L, frames_idx);
    lua_settop(L, frames_idx);
}

typedef struct ir_lua_expr_task_t {
    const reflow_expr_t *node;
    size_t parent;
    const char *field;
    size_t index;
} ir_lua_expr_task_t;

static const char *expr_type_name(reflow_expr_type_t type)
{
    switch (type) {
    case REFLOW_EXPR_LITERAL:
        return "literal";
    case REFLOW_EXPR_DOLLAR:
        return "dollar";
    case REFLOW_EXPR_AT:
        return "at";
    case REFLOW_EXPR_DOT:
        return "dot";
    case REFLOW_EXPR_MEMBER:
        return "member";
    case REFLOW_EXPR_UNARY:
        return "unary";
    case REFLOW_EXPR_BINARY:
        return "binary";
    case REFLOW_EXPR_TERNARY:
        return "ternary";
    case REFLOW_EXPR_CALL:
        return "call";
    case REFLOW_EXPR_OBJECT:
        return "object";
    case REFLOW_EXPR_ARRAY:
        return "array";
    }
    return "unknown";
}

static const char *expr_operator_name(reflow_expr_operator_t op)
{
    switch (op) {
    case REFLOW_EXPR_NOT:
        return "!";
    case REFLOW_EXPR_EQ:
        return "==";
    case REFLOW_EXPR_NE:
        return "!=";
    case REFLOW_EXPR_LE:
        return "<=";
    case REFLOW_EXPR_GE:
        return ">=";
    case REFLOW_EXPR_LT:
        return "<";
    case REFLOW_EXPR_GT:
        return ">";
    case REFLOW_EXPR_AND:
        return "&&";
    case REFLOW_EXPR_OR:
        return "||";
    case REFLOW_EXPR_COALESCE:
        return "??";
    }
    return "unknown";
}

static void set_literal_fields(lua_State *L, const reflow_value_t *value)
{
    switch (value->type) {
    case REFLOW_VALUE_NULL:
    case REFLOW_VALUE_UNDEFINED:
        lua_pushstring(L,
                       value->type == REFLOW_VALUE_NULL ? "null" : "undefined");
        lua_setfield(L, -2, "literal_type");
        return;
    case REFLOW_VALUE_BOOL:
        lua_pushliteral(L, "boolean");
        lua_setfield(L, -2, "literal_type");
        lua_pushboolean(L, value->as.boolean);
        lua_setfield(L, -2, "value");
        return;
    case REFLOW_VALUE_NUMBER:
        lua_pushliteral(L, "number");
        lua_setfield(L, -2, "literal_type");
        lua_pushnumber(L, (lua_Number)value->as.number);
        lua_setfield(L, -2, "value");
        return;
    case REFLOW_VALUE_STRING:
        lua_pushliteral(L, "string");
        lua_setfield(L, -2, "literal_type");
        set_string_field(L, "value", value->as.string.data,
                         value->as.string.len);
        return;
    case REFLOW_VALUE_ARRAY:
    case REFLOW_VALUE_OBJECT:
        break;
    }
    (void)luaL_error(L, "unsupported expression literal type");
}

/* Store the value at the stack top into the table that the work table keeps
 * under parent, either as a named field or at an array index. */
static void store_child(lua_State *L, int work_idx,
                        const ir_lua_expr_task_t *task)
{
    lua_rawgeti(L, work_idx, checked_index(L, task->parent));
    lua_insert(L, -2);
    if (task->field != NULL) {
        lua_setfield(L, -2, task->field);
    } else {
        lua_rawseti(L, -2, checked_index(L, task->index));
    }
    lua_pop(L, 1);
}

typedef struct ir_lua_expr_walk_t {
    lua_State *L;
    int tasks_idx;
    int work_idx;
    ir_lua_expr_task_t *tasks;
    size_t depth;
    size_t capacity;
    size_t tables;
} ir_lua_expr_walk_t;

static void push_task(ir_lua_expr_walk_t *walk, const reflow_expr_t *node,
                      size_t parent, const char *field, size_t index)
{
    if (walk->depth == walk->capacity) {
        walk->tasks = (ir_lua_expr_task_t *)grow_frames(
            walk->L, walk->tasks_idx, walk->tasks, &walk->capacity,
            sizeof(*walk->tasks));
    }
    walk->tasks[walk->depth++] = (ir_lua_expr_task_t){
        .node   = node,
        .parent = parent,
        .field  = field,
        .index  = index,
    };
}

/* Keep the table at the stack top in the work table and return its key. */
static size_t keep_table(ir_lua_expr_walk_t *walk)
{
    lua_pushvalue(walk->L, -1);
    lua_rawseti(walk->L, walk->work_idx,
                checked_index(walk->L, ++walk->tables));
    return walk->tables;
}

/* Create a list table under field of the table at the stack top, schedule
 * the listed nodes into it, and leave the stack unchanged. */
static void push_list_tasks(ir_lua_expr_walk_t *walk, const char *field,
                            const reflow_expr_list_t *list)
{
    lua_State *L              = walk->L;
    const reflow_expr_t *item = NULL;
    size_t id                 = 0;
    size_t index              = 0;

    lua_createtable(L, table_size_hint(list->count), 0);
    id = keep_table(walk);
    lua_setfield(L, -2, field);
    for (item = list->head; item != NULL; item = item->next) {
        push_task(walk, item, id, NULL, ++index);
    }
}

/* Push the table for an expression: { source = ..., root = <node> }. Nodes
 * are created from an explicit task stack, so deep expressions do not grow
 * the C stack. */
static void push_expression(lua_State *L, const reflow_expression_t *expression)
{
    ir_lua_expr_walk_t walk = {
        .L        = L,
        .capacity = IR_LUA_INITIAL_FRAMES,
    };
    int result_idx = 0;

    luaL_checkstack(L, 12, "converting an expression");
    lua_createtable(L, 0, 2);
    result_idx = lua_gettop(L);
    set_string_field(L, "source", expression->source.data,
                     expression->source.len);
    walk.tasks = (ir_lua_expr_task_t *)lua_newuserdata(
        L, walk.capacity * sizeof(*walk.tasks));
    walk.tasks_idx = lua_gettop(L);
    lua_newtable(L);
    walk.work_idx = lua_gettop(L);
    lua_pushvalue(L, result_idx);
    (void)keep_table(&walk);
    lua_pop(L, 1);
    push_task(&walk, expression->root, 1, "root", 0);

    while (walk.depth > 0) {
        ir_lua_expr_task_t task                 = walk.tasks[--walk.depth];
        const reflow_expr_t *node               = task.node;
        const reflow_expr_object_entry_t *entry = NULL;
        size_t id                               = 0;
        size_t index                            = 0;

        lua_createtable(L, 0, 8);
        lua_pushstring(L, expr_type_name(node->type));
        lua_setfield(L, -2, "type");
        set_size_field(L, "offset", node->offset);
        set_size_field(L, "length", node->length);
        set_string_field(L, "source", expression->source.data + node->offset,
                         node->length);
        switch (node->type) {
        case REFLOW_EXPR_LITERAL:
            set_literal_fields(L, node->as.literal);
            break;
        case REFLOW_EXPR_DOLLAR:
            break;
        case REFLOW_EXPR_AT:
        case REFLOW_EXPR_DOT:
            set_string_field(L, "name", node->as.scope.name.data,
                             node->as.scope.name.len);
            break;
        case REFLOW_EXPR_MEMBER:
            set_string_field(L, "property", node->as.member.property.data,
                             node->as.member.property.len);
            lua_pushboolean(L, node->as.member.optional);
            lua_setfield(L, -2, "optional");
            id = keep_table(&walk);
            push_task(&walk, node->as.member.object, id, "object", 0);
            break;
        case REFLOW_EXPR_UNARY:
            lua_pushstring(L, expr_operator_name(node->as.unary.op));
            lua_setfield(L, -2, "op");
            id = keep_table(&walk);
            push_task(&walk, node->as.unary.argument, id, "argument", 0);
            break;
        case REFLOW_EXPR_BINARY:
            lua_pushstring(L, expr_operator_name(node->as.binary.op));
            lua_setfield(L, -2, "op");
            id = keep_table(&walk);
            push_task(&walk, node->as.binary.left, id, "left", 0);
            push_task(&walk, node->as.binary.right, id, "right", 0);
            break;
        case REFLOW_EXPR_TERNARY:
            id = keep_table(&walk);
            push_task(&walk, node->as.ternary.test, id, "test", 0);
            push_task(&walk, node->as.ternary.consequent, id, "consequent", 0);
            push_task(&walk, node->as.ternary.alternate, id, "alternate", 0);
            break;
        case REFLOW_EXPR_CALL:
            set_string_field(L, "callee", node->as.call.callee.data,
                             node->as.call.callee.len);
            push_list_tasks(&walk, "arguments", &node->as.call.arguments);
            break;
        case REFLOW_EXPR_OBJECT:
            lua_createtable(L, table_size_hint(node->as.object.count), 0);
            for (entry = node->as.object.head; entry != NULL;
                 entry = entry->next) {
                lua_createtable(L, 0, 3);
                lua_pushboolean(L, entry->computed);
                lua_setfield(L, -2, "computed");
                id = keep_table(&walk);
                lua_rawseti(L, -2, checked_index(L, ++index));
                push_task(&walk, entry->key, id, "key", 0);
                push_task(&walk, entry->value, id, "value", 0);
            }
            lua_setfield(L, -2, "entries");
            break;
        case REFLOW_EXPR_ARRAY:
            push_list_tasks(&walk, "items", &node->as.array);
            break;
        }
        store_child(L, walk.work_idx, &task);
    }

    lua_settop(L, result_idx);
}

static void push_attrs(lua_State *L, const ir_attr_list_t *attrs)
{
    const ir_attr_t *attr = NULL;
    size_t index          = 0;

    lua_createtable(L, table_size_hint(attrs->count), 0);
    for (attr = attrs->head; attr != NULL; attr = attr->next) {
        lua_createtable(L, 0, 2);
        set_string_field(L, "name", attr->name.data, attr->name.len);
        set_string_field(L, "value", attr->value.data, attr->value.len);
        lua_rawseti(L, -2, checked_index(L, ++index));
    }
}

/* Push the table for one node. For an element, also push its empty children
 * table on top and return 1 so the caller can fill it. */
/* Set the structural annotations of an element; elements are named by
 * their document order so that the result stays a tree. */
static void push_structure(lua_State *L, const ir_structure_t *structure)
{
    set_size_field(L, "order", structure->order);
    set_size_field(L, "depth", structure->depth);
    if (structure->parent != NULL) {
        set_size_field(L, "parent", structure->parent->structure.order);
    }
    if (structure->branch_kind == IR_BRANCH_CHAIN) {
        set_size_field(L, "chain_branch", structure->branch_index);
    } else if (structure->branch_kind == IR_BRANCH_MATCH) {
        set_size_field(L, "match_branch", structure->branch_index);
    }
}

static int push_node_shell(lua_State *L, const ir_node_t *node)
{
    switch (node->type) {
    case IR_ELEMENT: {
        const ir_element_t *element = (const ir_element_t *)node;

        lua_createtable(L, 0, 7);
        lua_pushliteral(L, "element");
        lua_setfield(L, -2, "type");
        set_string_field(L, "tag_name", element->tag_name.data,
                         element->tag_name.len);
        set_size_field(L, "source_start", element->source_start);
        set_size_field(L, "source_end", element->source_end);
        push_structure(L, &element->structure);
        push_attrs(L, &element->attrs);
        lua_setfield(L, -2, "attrs");
        if (element->directives != NULL) {
            lua_createtable(L, 0, 1);
            if (element->directives->data_scopes != NULL) {
                push_value(L, element->directives->data_scopes);
                lua_setfield(L, -2, "data");
            }
            if (element->directives->text != NULL) {
                push_expression(L, element->directives->text);
                lua_setfield(L, -2, "text");
            }
            if (element->directives->html != NULL) {
                push_expression(L, element->directives->html);
                lua_setfield(L, -2, "html");
            }
            if (element->directives->include != NULL) {
                push_expression(L, element->directives->include);
                lua_setfield(L, -2, "include");
            }
            if (element->directives->bind.head != NULL) {
                const ir_bind_t *bind = NULL;
                size_t index          = 0;

                lua_createtable(
                    L, table_size_hint(element->directives->bind.count), 0);
                for (bind = element->directives->bind.head; bind != NULL;
                     bind = bind->next) {
                    push_expression(L, bind->expression);
                    set_string_field(L, "name", bind->name.data,
                                     bind->name.len);
                    lua_rawseti(L, -2, checked_index(L, ++index));
                }
                lua_setfield(L, -2, "bind");
            }
            if (element->directives->if_condition != NULL) {
                push_expression(L, element->directives->if_condition);
                lua_setfield(L, -2, "if");
            }
            if (element->directives->elseif_condition != NULL) {
                push_expression(L, element->directives->elseif_condition);
                lua_setfield(L, -2, "elseif");
            }
            if (element->directives->has_else) {
                lua_pushboolean(L, 1);
                lua_setfield(L, -2, "else");
            }
            if (element->directives->match_condition != NULL) {
                lua_createtable(L, 0, 2);
                push_expression(L, element->directives->match_condition);
                lua_setfield(L, -2, "condition");
                lua_createtable(
                    L,
                    table_size_hint(element->directives->match_branches.count),
                    0);
                lua_setfield(L, -2, "branches");
                lua_setfield(L, -2, "match");
            }
            if (element->directives->case_condition != NULL) {
                push_expression(L, element->directives->case_condition);
                lua_setfield(L, -2, "case");
            }
            if (element->directives->has_nocase) {
                lua_pushboolean(L, 1);
                lua_setfield(L, -2, "nocase");
            }
            if (element->directives->range != NULL) {
                const ir_for_t *range = element->directives->range;

                lua_createtable(L, 0, 4);
                set_string_field(L, "name", range->name.data, range->name.len);
                lua_pushnumber(L, (lua_Number)range->start);
                lua_setfield(L, -2, "start");
                lua_pushnumber(L, (lua_Number)range->stop);
                lua_setfield(L, -2, "stop");
                lua_pushnumber(L, (lua_Number)range->step);
                lua_setfield(L, -2, "step");
                lua_setfield(L, -2, "for");
            }
            if (element->directives->each != NULL) {
                const ir_each_t *each = element->directives->each;

                lua_createtable(L, 0, 3);
                set_string_field(L, "item", each->item.data, each->item.len);
                if (each->index.data != NULL) {
                    set_string_field(L, "index", each->index.data,
                                     each->index.len);
                }
                push_expression(L, each->collection);
                lua_setfield(L, -2, "collection");
                lua_setfield(L, -2, "each");
            }
            if (element->directives->has_break) {
                lua_pushboolean(L, 1);
                lua_setfield(L, -2, "break");
            }
            if (element->directives->break_condition != NULL) {
                push_expression(L, element->directives->break_condition);
                lua_setfield(L, -2, "break_if");
            }
            if (element->directives->with.head != NULL) {
                const ir_with_t *with = NULL;
                size_t index          = 0;

                lua_createtable(
                    L, table_size_hint(element->directives->with.count), 0);
                for (with = element->directives->with.head; with != NULL;
                     with = with->next) {
                    push_expression(L, with->expression);
                    set_string_field(L, "name", with->name.data,
                                     with->name.len);
                    lua_rawseti(L, -2, checked_index(L, ++index));
                }
                lua_setfield(L, -2, "with");
            }
            lua_setfield(L, -2, "directives");
            if (element->directives->invisible_marker) {
                lua_pushboolean(L, 1);
                lua_setfield(L, -2, "invisible_marker");
            }
        }
        lua_createtable(L, table_size_hint(element->children.count), 0);
        lua_pushvalue(L, -1);
        lua_setfield(L, -3, "children");
        if (element->directives != NULL &&
            element->directives->match_condition != NULL) {
            /* The branches of an x-match replace its children, so walk them
             * into directives.match.branches instead. */
            lua_pop(L, 1);
            lua_getfield(L, -1, "directives");
            lua_getfield(L, -1, "match");
            lua_getfield(L, -1, "branches");
            lua_replace(L, -3);
            lua_pop(L, 1);
            return NODE_BRANCHES;
        }
        return NODE_CHILDREN;
    }
    case IR_CHAIN: {
        const ir_chain_t *chain = (const ir_chain_t *)node;

        lua_createtable(L, 0, 4);
        lua_pushliteral(L, "chain");
        lua_setfield(L, -2, "type");
        set_size_field(L, "source_start", chain->source_start);
        set_size_field(L, "source_end", chain->source_end);
        lua_createtable(L, table_size_hint(chain->branches.count), 0);
        lua_pushvalue(L, -1);
        lua_setfield(L, -3, "branches");
        return NODE_BRANCHES;
    }
    case IR_TEXT: {
        const ir_text_t *text = (const ir_text_t *)node;

        lua_createtable(L, 0, 2);
        lua_pushliteral(L, "text");
        lua_setfield(L, -2, "type");
        set_string_field(L, "text", text->text.data, text->text.len);
        return NODE_LEAF;
    }
    case IR_COMMENT: {
        const ir_comment_t *comment = (const ir_comment_t *)node;

        lua_createtable(L, 0, 2);
        lua_pushliteral(L, "comment");
        lua_setfield(L, -2, "type");
        set_string_field(L, "text", comment->text.data, comment->text.len);
        return NODE_LEAF;
    }
    case IR_ROOT:
    default:
        break;
    }
    return luaL_error(L, "unsupported intermediate representation node type");
}

/* Push a list of elements as their document order numbers. */
static void push_element_list(lua_State *L, const ir_element_list_t *list)
{
    size_t i = 0;

    lua_createtable(L, table_size_hint(list->count), 0);
    for (i = 0; i < list->count; i++) {
        lua_pushinteger(L, (lua_Integer)list->items[i]->structure.order);
        lua_rawseti(L, -2, checked_index(L, i + 1));
    }
}

/* Push an index axis as { [key] = { order, ... } }. */
static void push_axis(lua_State *L, const ir_index_axis_t *axis)
{
    const ir_index_entry_t *entry = NULL;

    lua_createtable(L, 0, table_size_hint(axis->count));
    for (entry = axis->head; entry != NULL; entry = entry->next) {
        lua_pushlstring(L, entry->key.data, entry->key.len);
        push_element_list(L, &entry->elements);
        lua_rawset(L, -3);
    }
}

static void push_dom_index(lua_State *L, const ir_dom_index_t *index)
{
    lua_createtable(L, 0, 6);
    push_axis(L, &index->by_id);
    lua_setfield(L, -2, "by_id");
    push_axis(L, &index->by_class);
    lua_setfield(L, -2, "by_class");
    push_axis(L, &index->by_tag);
    lua_setfield(L, -2, "by_tag");
    push_axis(L, &index->by_attr_name);
    lua_setfield(L, -2, "by_attr_name");
    push_element_list(L, &index->elements);
    lua_setfield(L, -2, "elements");
    push_element_list(L, &index->includes);
    lua_setfield(L, -2, "includes");
}

/* ir:to_table() returns a new Lua table that mirrors the intermediate
 * representation. The tree is walked with explicit frames so that the C
 * stack does not grow with the HTML depth. */
static int to_table_lua(lua_State *L)
{
    const ir_t *ir              = ir_check(L, 1);
    ir_lua_node_frame_t *frames = NULL;
    size_t capacity             = IR_LUA_INITIAL_FRAMES;
    size_t depth                = 0;
    int result_idx              = 0;
    int frames_idx              = 0;
    int work_idx                = 0;

    if (ir->root == NULL) {
        return luaL_error(L, "intermediate representation has no root");
    }
    lua_settop(L, 1);
    luaL_checkstack(L, 12, "converting the intermediate representation");

    lua_createtable(L, 0, 3);
    result_idx = lua_gettop(L);
    set_string_field(L, "name", ir->name.data, ir->name.len);
    set_string_field(L, "html", ir->html.data, ir->html.len);

    frames =
        (ir_lua_node_frame_t *)lua_newuserdata(L, capacity * sizeof(*frames));
    frames_idx = lua_gettop(L);
    lua_newtable(L);
    work_idx = lua_gettop(L);

    lua_createtable(L, 0, 2);
    lua_pushliteral(L, "root");
    lua_setfield(L, -2, "type");
    lua_createtable(L, table_size_hint(ir->root->children.count), 0);
    lua_pushvalue(L, -1);
    lua_setfield(L, -3, "children");
    lua_rawseti(L, work_idx, 1);
    lua_setfield(L, result_idx, "root");
    frames[0] = (ir_lua_node_frame_t){
        .next = ir->root->children.head,
    };
    depth = 1;

    while (depth > 0) {
        ir_lua_node_frame_t *frame = &frames[depth - 1];
        const ir_node_t *node      = NULL;
        const ir_branch_t *branch  = NULL;
        size_t index               = 0;
        int kind                   = NODE_LEAF;

        if (frame->next != NULL) {
            node        = frame->next;
            frame->next = node->next;
        } else if (frame->branch != NULL) {
            branch        = frame->branch;
            node          = branch->node;
            frame->branch = branch->next;
        } else {
            lua_pushnil(L);
            lua_rawseti(L, work_idx, checked_index(L, depth));
            depth--;
            continue;
        }
        index = ++frame->count;

        lua_rawgeti(L, work_idx, checked_index(L, depth));
        if (branch != NULL) {
            lua_createtable(L, 0, 2);
            if (branch->condition != NULL) {
                push_expression(L, branch->condition);
                lua_setfield(L, -2, "condition");
            }
        }
        kind = push_node_shell(L, node);
        if (kind != NODE_LEAF) {
            const ir_node_t *first_child    = NULL;
            const ir_branch_t *first_branch = NULL;

            if (kind == NODE_CHILDREN) {
                first_child = ((const ir_element_t *)node)->children.head;
            } else if (node->type == IR_CHAIN) {
                first_branch = ((const ir_chain_t *)node)->branches.head;
            } else {
                first_branch = ((const ir_element_t *)node)
                                   ->directives->match_branches.head;
            }
            if (first_child == NULL && first_branch == NULL) {
                lua_pop(L, 1);
            } else {
                if (depth == capacity) {
                    frames = (ir_lua_node_frame_t *)grow_frames(
                        L, frames_idx, frames, &capacity, sizeof(*frames));
                }
                lua_rawseti(L, work_idx, checked_index(L, depth + 1));
                frames[depth] = (ir_lua_node_frame_t){
                    .next   = first_child,
                    .branch = first_branch,
                };
                depth++;
            }
        }
        if (branch != NULL) {
            lua_setfield(L, -2, "node");
        }
        lua_rawseti(L, -2, checked_index(L, index));
        lua_pop(L, 1);
    }

    lua_settop(L, result_idx);
    if (ir->index != NULL) {
        push_dom_index(L, ir->index);
        lua_setfield(L, result_idx, "index");
    }
    return 1;
}

/* ir:retained() returns the memory the intermediate representation holds. The
 * strings of its name and HTML belong to Lua and are not included. */
static int retained_lua(lua_State *L)
{
    const arena_t *arena = ir_arena(ir_check(L, 1));

    lua_pushinteger(L, arena == NULL ? 0 : (lua_Integer)arena_retained(arena));
    return 1;
}

void ir_lua_init(lua_State *L)
{
    luaL_getmetatable(L, REFLOW_IR_MT);
    lua_createtable(L, 0, 2);
    lua_pushcfunction(L, to_table_lua);
    lua_setfield(L, -2, "to_table");
    lua_pushcfunction(L, retained_lua);
    lua_setfield(L, -2, "retained");
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);
}
