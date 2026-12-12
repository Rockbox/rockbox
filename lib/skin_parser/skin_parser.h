/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2010 Robert Bieber
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 ****************************************************************************/

#ifndef GENERIC_PARSER_H
#define GENERIC_PARSER_H

#ifdef __cplusplus
extern "C"
{
#endif
#include <stdlib.h>
#include <stdbool.h>

#if defined(ROCKBOX) && !defined(__PCTOOL__)
/* Use this type and macro to convert a pointer from the
 * skin buffer to a useable pointer */
typedef long skinoffset_t;
/*
 * The statement-expression here is needed to work around a
 * bogus -Waddress warning produced by GCC 12 when this macro
 * is used like "if (!SKINOFFSETTOPTR(...))".
 *
 * Related:
 * https://gcc.gnu.org/bugzilla/show_bug.cgi?id=102967
 * https://godbolt.org/z/YEY4Yzdnf
 */
#define SKINOFFSETTOPTR(base, offset) \
    ({ void *__p = ((offset) < 0 ? NULL : ((void*)&base[offset])); __p; })
#define PTRTOSKINOFFSET(base, pointer) \
    ((pointer) ? ((void*)pointer-(void*)base) : INVALID_OFFSET)
/* Use this macro when declaring a variable to self-document the code.
 * type is the actual type being pointed to (i.e OFFSETTYPE(char*) foo )
 *
 * WARNING: Don't use the PTRTOSKINOFFSET() around a function call as it wont
 * do what you expect.
 */
#define OFFSETTYPE(type) skinoffset_t
#define OFFSETTYPE_OFFSET
/* true if a parse function's result, as stored with skin_buffer_to_offset(),
   is NULL: it failed */
#define SKIN_PARSE_FAILED(stored) ((stored) < 0)
#else
#define SKINOFFSETTOPTR(base, offset) offset
#define PTRTOSKINOFFSET(base, pointer) pointer
#define OFFSETTYPE(type) type
#define SKIN_PARSE_FAILED(stored) ((stored) == NULL)
#endif

/********************************************************************
 ****** Data Structures *********************************************
 *******************************************************************/

/* Possible types of element in a WPS file */
enum skin_element_type
{
    UNKNOWN = -1,
    VIEWPORT,
    LINE_ALTERNATOR,
    LINE,
    CONDITIONAL,
    TAG,
    TEXT,
    COMMENT,
};

enum skin_errorcode
{
    MEMORY_LIMIT_EXCEEDED,
    NEWLINE_EXPECTED,
    ILLEGAL_TAG,
    ARGLIST_EXPECTED,
    TOO_MANY_ARGS,
    DEFAULT_NOT_ALLOWED,
    UNEXPECTED_NEWLINE,
    INSUFFICIENT_ARGS,
    INT_EXPECTED,
    DECIMAL_EXPECTED,
    SEPARATOR_EXPECTED,
    CLOSE_EXPECTED,
    MULTILINE_EXPECTED,
    GOT_CALLBACK_ERROR,
    NESTED_TOO_DEEP,
    DEPTH_LIMIT_EXCEEDED
};

/* Holds a tag parameter, either numeric or text */
struct skin_tag_parameter
{
    enum
    {
        INTEGER,
        DECIMAL, /* stored in data.number as (whole*10)+part */
        PERCENT, /* stored in data.number as (whole*10)+part */
        STRING,
        CODE,
        DEFAULT
    } type;

    char type_code;

    union
    {
        int number;
        OFFSETTYPE(char*) text;
        OFFSETTYPE(struct skin_element*) code;
    } data;
};

/* Defines an element of a SKIN file,
 *
 * This is allocated a lot, so it's optimized for size */
struct skin_element
{
    /* Link to the next element */
    OFFSETTYPE(struct skin_element*) next;
    /* Pointer to an array of children */
    OFFSETTYPE(struct skin_element**) children;
    /* Placeholder for element data
     * TEXT and COMMENT uses it for the text string
     * TAG, VIEWPORT, LINE, etc may use it for post parse extra storage
     */
    OFFSETTYPE(void*) data;

    /* The tag or conditional name */
    const struct tag_info *tag;

    /* Pointer to an array of parameters */
    OFFSETTYPE(struct skin_tag_parameter*) params;

    /* Number of elements in the children array */
    short children_count;
    /* The line on which it's defined in the source file */
    short line;
    /* Defines what type of element it is */
    enum skin_element_type type;
    /* Number of elements in the params array */
    char params_count;
    bool is_conditional;
};

enum skin_cb_returnvalue
{
    CALLBACK_ERROR = -128,
    FEATURE_NOT_AVAILABLE,
    CALLBACK_OK = 0,
    /* > 0 reserved for future use */
};
typedef int (*skin_callback)(struct skin_element* element, void* data);

/***********************************************************************
 ***** Functions *******************************************************
 **********************************************************************/

/* Parses a WPS document and returns a list of skin_element
   structures. */
#ifdef ROCKBOX
struct skin_element* skin_parse(const char* document,
                                skin_callback callback, void* callback_data);
#else
struct skin_element* skin_parse(const char* document);
#endif

/* Nesting limits.
 *
 * Parsing and drawing recurse once per level of nesting (conditionals and
 * tags taking code arguments; else-if chain links don't count), and stacks
 * are small. A skin may nest SKIN_MAX_DEPTH levels deep and no deeper, on
 * every build, so that a theme behaves the same on every player: deeper
 * skins are rejected, by checkwps too. The simulator, which has no such
 * stack, loads them but warns.
 *
 * The SKIN_*_STACK_RESERVE values are the stack that must be left before
 * going one level deeper: if a firmware change ever makes the stack too
 * small for SKIN_MAX_DEPTH levels, the skin is rejected (or a branch left
 * undrawn) instead of the stack overflowing. */
#define SKIN_MAX_DEPTH 16
#if defined(ROCKBOX) && !defined(__PCTOOL__)
/* parsing: the deepest tag callback needs about 700 bytes */
#define SKIN_PARSE_STACK_RESERVE 1536
/* skipping over a tag (skip_tag() recurses on its own) */
#define SKIN_SKIP_STACK_RESERVE 1024
/* drawing: text, images and token values at the bottom */
#define SKIN_RENDER_STACK_RESERVE 1536
/* evaluating %if(), whose arguments nest */
#define SKIN_IF_TAG_STACK_RESERVE 1024
#endif

/* How deeply the last skin_parse() nested */
int skin_parse_max_depth(void);
/* Memory management functions */
char* skin_alloc_string(int length);

void skin_free_tree(struct skin_element* root);


#ifdef __cplusplus
}
#endif

#endif /* GENERIC_PARSER_H */
