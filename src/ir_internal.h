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

#ifndef REFLOW_IR_INTERNAL_H
#define REFLOW_IR_INTERNAL_H

#include <lua.h>
#include <stddef.h>

#include "arena.h"
#include "ir.h"
#include "value.h"

typedef struct ir_node_private_t {
    ir_t *owner;
    ir_node_t *parent;
    unsigned int linked;
} ir_node_private_t;

typedef struct ir_owner_internal_t {
    ir_t public;
    arena_t *arena;
} ir_owner_internal_t;

typedef struct ir_root_internal_t {
    ir_root_t public;
    ir_node_private_t private;
} ir_root_internal_t;

typedef struct ir_element_internal_t {
    ir_element_t public;
    ir_node_private_t private;
} ir_element_internal_t;

typedef struct ir_text_internal_t {
    ir_text_t public;
    ir_node_private_t private;
} ir_text_internal_t;

typedef struct ir_comment_internal_t {
    ir_comment_t public;
    ir_node_private_t private;
} ir_comment_internal_t;

void ir_init_metatable(lua_State *L);
ir_t *ir_new(lua_State *L);
/* The arena that holds the nodes, strings, values, expressions and the DOM
 * index of the IR. They live as long as the IR and are never released one by
 * one, so they are cut from it without a header; what a failed build leaves
 * behind goes away with the IR. Memory that is released during the build
 * belongs elsewhere. */
arena_t *ir_arena(ir_t *ir);
/* Make the IR at owner_idx refer to the Lua strings at name_idx and html_idx.
 * They are kept in its owner table instead of being copied: the collector does
 * not move a string, so the addresses stay valid as long as the IR lives. The
 * indexes must be absolute. */
void ir_set_source(lua_State *L, int owner_idx, ir_t *ir, int name_idx,
                   int html_idx);
ir_node_t *ir_node_parent(ir_node_t *node);

ir_root_t *ir_new_root(ir_t *ir);
ir_element_t *ir_new_element(ir_t *ir, const char *tag_name,
                             size_t tag_name_len, size_t source_start,
                             size_t source_end);
ir_text_t *ir_new_text(ir_t *ir, const char *text, size_t text_len);
ir_comment_t *ir_new_comment(ir_t *ir, const char *text, size_t text_len);

int ir_append_child(ir_node_t *parent, ir_node_t *child);
int ir_append_attr(ir_element_t *element, const char *name, size_t name_len,
                   const char *value, size_t value_len);
int ir_element_has_data(const ir_element_t *element);
int ir_set_data(ir_element_t *element, reflow_value_t *scopes);
int ir_element_has_text(const ir_element_t *element);
int ir_set_text(ir_element_t *element,
                const struct reflow_expression_t *expression);
int ir_element_has_html(const ir_element_t *element);
int ir_set_html(ir_element_t *element,
                const struct reflow_expression_t *expression);
int ir_element_has_include(const ir_element_t *element);
int ir_element_has_bind(const ir_element_t *element, const char *name,
                        size_t name_len);
int ir_append_bind(ir_element_t *element, const char *name, size_t name_len,
                   const struct reflow_expression_t *expression);
int ir_element_has_if(const ir_element_t *element);
int ir_set_if(ir_element_t *element,
              const struct reflow_expression_t *expression);
int ir_element_has_elseif(const ir_element_t *element);
int ir_set_elseif(ir_element_t *element,
                  const struct reflow_expression_t *expression);
int ir_element_has_else(const ir_element_t *element);
int ir_set_else(ir_element_t *element);
int ir_element_has_match(const ir_element_t *element);
int ir_set_match(ir_element_t *element,
                 const struct reflow_expression_t *expression);
int ir_element_has_case(const ir_element_t *element);
int ir_set_case(ir_element_t *element,
                const struct reflow_expression_t *expression);
int ir_element_has_nocase(const ir_element_t *element);
int ir_set_nocase(ir_element_t *element);
int ir_element_has_for(const ir_element_t *element);
int ir_set_for(ir_element_t *element, const char *name, size_t name_len,
               double start, double stop, double step);
int ir_element_has_each(const ir_element_t *element);
int ir_set_each(ir_element_t *element, const char *item, size_t item_len,
                const char *index, size_t index_len,
                const struct reflow_expression_t *collection);
int ir_element_has_break(const ir_element_t *element);
int ir_set_break(ir_element_t *element);
int ir_element_has_break_if(const ir_element_t *element);
int ir_set_break_if(ir_element_t *element,
                    const struct reflow_expression_t *expression);
int ir_element_is_control_only(const ir_element_t *element);
int ir_set_invisible_marker(ir_element_t *element);
int ir_append_match_branch(ir_t *ir, ir_element_t *element,
                           const struct reflow_expression_t *condition,
                           ir_node_t *node);
ir_chain_t *ir_new_chain(ir_t *ir, size_t source_start, size_t source_end);
int ir_chain_append_branch(ir_t *ir, ir_chain_t *chain,
                           const struct reflow_expression_t *condition,
                           ir_node_t *node);
ir_node_list_t *ir_node_children(ir_node_t *node);
int ir_element_has_with(const ir_element_t *element, const char *name,
                        size_t name_len);
int ir_append_with(ir_element_t *element, const char *name, size_t name_len,
                   const struct reflow_expression_t *expression);
int ir_set_include(ir_element_t *element,
                   const struct reflow_expression_t *expression);

#endif /* REFLOW_IR_INTERNAL_H */
