/*
 * Copyright 2017 Jactry Zeng for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

/*
 * This is not a PowerShell implementation. It supports the small subset that applications commonly
 * use to retrieve system information: Get-CimInstance and Get-WmiObject, optionally piped to
 * Select-Object, Format-List and ConvertTo-Json, plus simple output commands.
 *
 * A command is parsed completely before anything is executed. If any part of it isn't supported it
 * is ignored as a whole, since skipping only e.g. a filter would return wrong results.
 *
 * Known difference: when all the properties of an object are requested, only the WMI properties are
 * returned, without the ones that PowerShell adds such as CimClass or PSComputerName.
 */

#define COBJMACROS

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#include "windef.h"
#include "winbase.h"
#include "wincon.h"
#include "winnls.h"
#include "initguid.h"
#include "objidl.h"
#include "oleauto.h"
#include "wbemcli.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(powershell);

enum error_action
{
    ERROR_ACTION_DEFAULT,
    ERROR_ACTION_CONTINUE,
    ERROR_ACTION_SILENT,
    ERROR_ACTION_STOP,
};

static UINT input_cp, output_cp;
static int exit_code;
static BOOL stopped;  /* the current script has been stopped by an error */
static enum error_action error_action = ERROR_ACTION_CONTINUE;

static void *xrealloc( void *ptr, size_t size )
{
    if (!(ptr = realloc( ptr, size )))
    {
        ERR( "out of memory\n" );
        ExitProcess( 1 );
    }
    return ptr;
}

static WCHAR *xwcsndup( const WCHAR *str, size_t len )
{
    WCHAR *ret = xrealloc( NULL, (len + 1) * sizeof(WCHAR) );
    memcpy( ret, str, len * sizeof(WCHAR) );
    ret[len] = 0;
    return ret;
}

/* growable string */
struct buffer
{
    WCHAR *str;
    size_t len;
    size_t size;
};

static void append_len( struct buffer *buf, const WCHAR *str, size_t len )
{
    if (buf->len + len + 1 > buf->size)
    {
        buf->size = max( buf->size * 2, buf->len + len + 1 );
        buf->str = xrealloc( buf->str, buf->size * sizeof(WCHAR) );
    }
    memcpy( buf->str + buf->len, str, len * sizeof(WCHAR) );
    buf->len += len;
    buf->str[buf->len] = 0;
}

static void append( struct buffer *buf, const WCHAR *str )
{
    append_len( buf, str, wcslen( str ) );
}

static void append_spaces( struct buffer *buf, unsigned int count )
{
    while (count--) append_len( buf, L" ", 1 );
}

/* list of strings */
struct strings
{
    WCHAR      **str;
    unsigned int count;
};

static void add_string( struct strings *list, WCHAR *str )
{
    list->str = xrealloc( list->str, (list->count + 1) * sizeof(*list->str) );
    list->str[list->count++] = str;
}

static void free_strings( struct strings *list )
{
    unsigned int i;
    for (i = 0; i < list->count; i++) free( list->str[i] );
    free( list->str );
}

static void write_handle( DWORD std, const WCHAR *str, size_t len )
{
    HANDLE handle = GetStdHandle( std );
    DWORD count, mode;
    char *data, *ptr;
    int size;

    if (!len) return;
    if (GetConsoleMode( handle, &mode ))
    {
        WriteConsoleW( handle, str, len, &count, NULL );
        return;
    }
    size = WideCharToMultiByte( output_cp, 0, str, len, NULL, 0, NULL, NULL );
    ptr = data = xrealloc( NULL, size );
    WideCharToMultiByte( output_cp, 0, str, len, data, size, NULL, NULL );
    while (size > 0 && WriteFile( handle, ptr, size, &count, NULL ) && count)
    {
        ptr += count;
        size -= count;
    }
    free( data );
}

/***********************************************************************
 * Parser
 */

enum token
{
    TOKEN_END,
    TOKEN_SEPARATOR,    /* semicolon or end of line */
    TOKEN_PIPE,
    TOKEN_COMMA,
    TOKEN_OPEN,
    TOKEN_CLOSE,
    TOKEN_WORD,
    TOKEN_STRING,       /* quoted string */
    TOKEN_UNSUPPORTED,
};

struct parser
{
    const WCHAR  *ptr;
    enum token    token;
    struct buffer text;  /* contents of words and strings */
};

enum command_type
{
    COMMAND_NONE,
    COMMAND_WRITE,
    COMMAND_WRITE_HOST,
    COMMAND_QUERY,
    COMMAND_SET_ENCODING,
    COMMAND_SET_ERROR_ACTION,
    COMMAND_EXIT,
};

enum output_format
{
    FORMAT_DEFAULT,
    FORMAT_LIST,
    FORMAT_JSON,
    FORMAT_VALUE,        /* values of a single property */
};

struct command
{
    enum command_type  type;
    struct strings     args;
    int                code;           /* exit code */
    BOOL               input_utf8;
    BOOL               output_utf8;
    enum error_action  action;
    /* query */
    BOOL               cim;            /* Get-CimInstance, as opposed to Get-WmiObject */
    BOOL               expression;     /* (query).property */
    WCHAR             *class;
    WCHAR             *namespace;
    WCHAR             *filter;
    WCHAR             *query;
    struct strings     select;         /* Select-Object properties, all of them if empty */
    BOOL               select_all;
    unsigned int       first;          /* maximum number of objects */
    enum output_format format;
    struct strings     list;           /* Format-List properties, all of them if empty */
    BOOL               list_all;
    WCHAR             *value;          /* property for FORMAT_VALUE */
    BOOL               compress;
};

static void free_command( struct command *cmd )
{
    free_strings( &cmd->args );
    free_strings( &cmd->select );
    free_strings( &cmd->list );
    free( cmd->class );
    free( cmd->namespace );
    free( cmd->filter );
    free( cmd->query );
    free( cmd->value );
}

static BOOL is_blank( WCHAR c )
{
    return c == ' ' || c == '\t' || c == 0xa0;
}

/* these are equivalent to the ASCII characters */
static BOOL is_unicode_quote( WCHAR c )
{
    return c >= 0x2018 && c <= 0x201e;
}

static BOOL is_unicode_dash( WCHAR c )
{
    return c >= 0x2013 && c <= 0x2015;
}

static BOOL is_delimiter( WCHAR c )
{
    return !c || is_blank( c ) || wcschr( L"\r\n;|,()", c );
}

static enum token parse_string( struct parser *parser )
{
    WCHAR quote = *parser->ptr++;

    for (;;)
    {
        WCHAR c = *parser->ptr;

        if (!c) return TOKEN_UNSUPPORTED;  /* unterminated */
        parser->ptr++;
        if (c == quote)
        {
            if (*parser->ptr != quote) break;
            parser->ptr++;  /* doubled quote */
        }
        else if (is_unicode_quote( c )) return TOKEN_UNSUPPORTED;
        else if (quote == '"' && (c == '$' || c == '`')) return TOKEN_UNSUPPORTED;
        append_len( &parser->text, &c, 1 );
    }
    return is_delimiter( *parser->ptr ) ? TOKEN_STRING : TOKEN_UNSUPPORTED;
}

static enum token next_token( struct parser *parser )
{
    const WCHAR *start;

    parser->text.len = 0;
    append( &parser->text, L"" );

    while (is_blank( *parser->ptr )) parser->ptr++;
    if (*parser->ptr == '#') while (*parser->ptr && !wcschr( L"\r\n", *parser->ptr )) parser->ptr++;

    switch (*parser->ptr)
    {
    case 0:    return parser->token = TOKEN_END;
    case '\r':
    case '\n':
    case ';':  parser->ptr++; return parser->token = TOKEN_SEPARATOR;
    case '|':
        if (*++parser->ptr == '|') return parser->token = TOKEN_UNSUPPORTED;
        return parser->token = TOKEN_PIPE;
    case ',':  parser->ptr++; return parser->token = TOKEN_COMMA;
    case '(':  parser->ptr++; return parser->token = TOKEN_OPEN;
    case ')':  parser->ptr++; return parser->token = TOKEN_CLOSE;
    case '"':
    case '\'': return parser->token = parse_string( parser );
    }

    if (is_unicode_dash( *parser->ptr )) return parser->token = TOKEN_UNSUPPORTED;
    for (start = parser->ptr; !is_delimiter( *parser->ptr ); parser->ptr++)
    {
        if (wcschr( L"`$&<>@{}\"'", *parser->ptr )) return parser->token = TOKEN_UNSUPPORTED;
        if (is_unicode_quote( *parser->ptr )) return parser->token = TOKEN_UNSUPPORTED;
    }
    append_len( &parser->text, start, parser->ptr - start );
    /* these change how the following arguments are parsed */
    if (!wcscmp( parser->text.str, L"--" ) || !wcscmp( parser->text.str, L"--%" ))
        return parser->token = TOKEN_UNSUPPORTED;
    return parser->token = TOKEN_WORD;
}

/* line breaks don't end the statement after some tokens */
static enum token next_token_skip_newlines( struct parser *parser )
{
    do
    {
        while (is_blank( *parser->ptr ) || *parser->ptr == '\r' || *parser->ptr == '\n') parser->ptr++;
        next_token( parser );
    } while (parser->token == TOKEN_SEPARATOR && parser->ptr[-1] != ';');
    return parser->token;
}

static BOOL is_end_of_statement( const struct parser *parser )
{
    return parser->token == TOKEN_END || parser->token == TOKEN_SEPARATOR;
}

static BOOL is_value( const struct parser *parser )
{
    return parser->token == TOKEN_WORD || parser->token == TOKEN_STRING;
}

static BOOL is_parameter( const struct parser *parser )
{
    return parser->token == TOKEN_WORD && parser->text.str[0] == '-' && iswalpha( parser->text.str[1] );
}

/* parameter names can be abbreviated */
static BOOL match_parameter( const struct parser *parser, const WCHAR *name, unsigned int min_len )
{
    const WCHAR *str = parser->text.str + 1;
    size_t len = wcslen( str );

    return len >= min_len && len <= wcslen( name ) && !wcsnicmp( str, name, len );
}

static WCHAR *token_dup( const struct parser *parser )
{
    return xwcsndup( parser->text.str, parser->text.len );
}

static BOOL parse_parameter_value( struct parser *parser, WCHAR **ret )
{
    next_token( parser );
    if (!is_value( parser ) || is_parameter( parser )) return FALSE;
    free( *ret );
    *ret = token_dup( parser );
    next_token( parser );
    return TRUE;
}

static BOOL parse_number( struct parser *parser, unsigned int *ret )
{
    WCHAR *str = NULL, *end;
    BOOL valid;

    if (!parse_parameter_value( parser, &str )) return FALSE;
    *ret = wcstoul( str, &end, 10 );
    valid = iswdigit( *str ) && !*end;
    free( str );
    return valid;
}

/* parse a comma-separated list of properties */
static BOOL parse_properties( struct parser *parser, struct strings *list, BOOL *all )
{
    if (list->count || *all) return FALSE;
    for (;;)
    {
        if (!is_value( parser ) || !parser->text.len) return FALSE;
        if (!wcscmp( parser->text.str, L"*" )) *all = TRUE;
        else if (wcspbrk( parser->text.str, L"*?[" )) return FALSE;
        else add_string( list, token_dup( parser ));
        if (next_token( parser ) != TOKEN_COMMA) break;
        next_token_skip_newlines( parser );
    }
    /* mixing a wildcard with explicit names is not supported */
    return !*all || !list->count;
}

static enum error_action get_error_action( const WCHAR *str )
{
    static const struct { const WCHAR *name; enum error_action action; } actions[] =
    {
        { L"SilentlyContinue", ERROR_ACTION_SILENT },
        { L"Ignore",           ERROR_ACTION_SILENT },
        { L"Continue",         ERROR_ACTION_CONTINUE },
        { L"Stop",             ERROR_ACTION_STOP },
        { L"0",                ERROR_ACTION_SILENT },
        { L"1",                ERROR_ACTION_STOP },
        { L"2",                ERROR_ACTION_CONTINUE },
        { L"4",                ERROR_ACTION_SILENT },
    };
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(actions); i++) if (!wcsicmp( str, actions[i].name )) return actions[i].action;
    return ERROR_ACTION_DEFAULT;
}

static BOOL parse_query( struct parser *parser, struct command *cmd )
{
    cmd->type = COMMAND_QUERY;
    cmd->first = ~0u;
    next_token( parser );
    while (is_value( parser ))
    {
        if (!is_parameter( parser ))
        {
            if (cmd->class) return FALSE;
            cmd->class = token_dup( parser );
            next_token( parser );
        }
        else if (match_parameter( parser, cmd->cim ? L"ClassName" : L"Class", 2 ))
        {
            if (cmd->class || !parse_parameter_value( parser, &cmd->class )) return FALSE;
        }
        else if (match_parameter( parser, L"Namespace", 1 ))
        {
            WCHAR *p;

            if (!parse_parameter_value( parser, &cmd->namespace )) return FALSE;
            for (p = cmd->namespace; *p; p++) if (*p == '/') *p = '\\';
        }
        else if (match_parameter( parser, L"Filter", 1 ))
        {
            if (!parse_parameter_value( parser, &cmd->filter )) return FALSE;
        }
        else if (match_parameter( parser, L"Query", 1 ))
        {
            if (!parse_parameter_value( parser, &cmd->query )) return FALSE;
        }
        else if (match_parameter( parser, L"ErrorAction", 6 ) || match_parameter( parser, L"EA", 2 ))
        {
            WCHAR *action = NULL;

            if (!parse_parameter_value( parser, &action )) return FALSE;
            cmd->action = get_error_action( action );
            free( action );
            if (cmd->action == ERROR_ACTION_DEFAULT) return FALSE;
        }
        else return FALSE;
    }
    /* the class must be a plain name since it is used to build the query */
    if (cmd->class && (!*cmd->class || wcsspn( cmd->class, L"abcdefghijklmnopqrstuvwxyz"
                                               "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_" ) != wcslen( cmd->class )))
        return FALSE;
    if (cmd->query) return !cmd->class && !cmd->filter && !wcsnicmp( cmd->query, L"SELECT ", 7 );
    return cmd->class != NULL;
}

static BOOL parse_select( struct parser *parser, struct command *cmd )
{
    next_token( parser );
    while (is_value( parser ))
    {
        if (!is_parameter( parser ))
        {
            if (!parse_properties( parser, &cmd->select, &cmd->select_all )) return FALSE;
        }
        else if (match_parameter( parser, L"Property", 1 ))
        {
            next_token( parser );
            if (!parse_properties( parser, &cmd->select, &cmd->select_all )) return FALSE;
        }
        else if (match_parameter( parser, L"ExpandProperty", 3 ))
        {
            if (!parse_parameter_value( parser, &cmd->value ) || wcspbrk( cmd->value, L"*?[" )) return FALSE;
            cmd->format = FORMAT_VALUE;
        }
        else if (match_parameter( parser, L"First", 1 ))
        {
            if (!parse_number( parser, &cmd->first )) return FALSE;
        }
        else return FALSE;
    }
    return !cmd->value || (!cmd->select.count && !cmd->select_all);
}

static BOOL parse_format_list( struct parser *parser, struct command *cmd )
{
    cmd->format = FORMAT_LIST;
    next_token( parser );
    while (is_value( parser ))
    {
        if (is_parameter( parser ))
        {
            if (!match_parameter( parser, L"Property", 1 )) return FALSE;
            next_token( parser );
        }
        if (!parse_properties( parser, &cmd->list, &cmd->list_all )) return FALSE;
    }
    return TRUE;
}

static BOOL parse_convert_to_json( struct parser *parser, struct command *cmd )
{
    unsigned int depth;

    cmd->format = FORMAT_JSON;
    next_token( parser );
    while (is_value( parser ))
    {
        if (!is_parameter( parser )) return FALSE;
        if (match_parameter( parser, L"Compress", 1 ))
        {
            cmd->compress = TRUE;
            next_token( parser );
        }
        else if (match_parameter( parser, L"Depth", 1 ))
        {
            /* there are no nested objects */
            if (!parse_number( parser, &depth )) return FALSE;
        }
        else return FALSE;
    }
    return TRUE;
}

/* PowerShell adds some properties to the ones that are returned by WMI */
static BOOL is_builtin_property( const struct command *cmd, const WCHAR *name )
{
    static const WCHAR *const names[] =
    {
        L"Count", L"Length", L"PSComputerName", L"CimClass", L"CimInstanceProperties", L"CimSystemProperties",
        L"Scope", L"Options", L"ClassPath", L"Properties", L"SystemProperties", L"Qualifiers",
    };
    static const WCHAR *const process_names[] = { L"ProcessName", L"Path", L"Handles", L"VM", L"WS" };
    unsigned int i;

    if (!wcsncmp( name, L"__", 2 )) return TRUE;
    for (i = 0; i < (cmd->cim ? 6 : ARRAY_SIZE(names)); i++) if (!wcsicmp( name, names[i] )) return TRUE;
    if (cmd->class && wcsicmp( cmd->class, L"Win32_Process" )) return FALSE;
    for (i = 0; i < ARRAY_SIZE(process_names); i++) if (!wcsicmp( name, process_names[i] )) return TRUE;
    return FALSE;
}

static BOOL check_properties( const struct command *cmd )
{
    unsigned int i;

    for (i = 0; i < cmd->select.count; i++) if (is_builtin_property( cmd, cmd->select.str[i] )) return FALSE;
    for (i = 0; i < cmd->list.count; i++) if (is_builtin_property( cmd, cmd->list.str[i] )) return FALSE;
    return !cmd->value || !is_builtin_property( cmd, cmd->value );
}

static BOOL is_query_command( const struct parser *parser, BOOL *cim )
{
    if (parser->token != TOKEN_WORD) return FALSE;
    *cim = !wcsicmp( parser->text.str, L"Get-CimInstance" ) || !wcsicmp( parser->text.str, L"gcim" );
    return *cim || !wcsicmp( parser->text.str, L"Get-WmiObject" ) || !wcsicmp( parser->text.str, L"gwmi" );
}

static BOOL parse_pipeline( struct parser *parser, struct command *cmd )
{
    BOOL selected = FALSE;

    while (parser->token == TOKEN_PIPE)
    {
        if (cmd->format != FORMAT_DEFAULT) return FALSE;
        if (next_token_skip_newlines( parser ) != TOKEN_WORD) return FALSE;
        if (!wcsicmp( parser->text.str, L"Select-Object" ) || !wcsicmp( parser->text.str, L"select" ))
        {
            if (selected || !parse_select( parser, cmd )) return FALSE;
            selected = TRUE;
        }
        else if (!wcsicmp( parser->text.str, L"Format-List" ) || !wcsicmp( parser->text.str, L"fl" ))
        {
            if (!parse_format_list( parser, cmd )) return FALSE;
        }
        else if (!wcsicmp( parser->text.str, L"ConvertTo-Json" ))
        {
            if (!parse_convert_to_json( parser, cmd )) return FALSE;
        }
        else return FALSE;
    }

    if (cmd->format == FORMAT_DEFAULT)
    {
        /* up to 4 properties are displayed as a table, and most classes have a specific view */
        if (cmd->select.count <= 4) return FALSE;
        cmd->format = FORMAT_LIST;
    }
    else if (cmd->format == FORMAT_LIST && !cmd->list.count && !cmd->list_all &&
             !cmd->select.count && !cmd->select_all)
    {
        /* only a few properties are displayed by default, depending on the class */
        return FALSE;
    }
    return check_properties( cmd );
}

/* parse variable and property assignments, only the ones that set encodings and preferences are supported */
static BOOL parse_assignment( struct parser *parser, struct command *cmd )
{
    static const WCHAR *const encodings[] =
    {
        L"[System.Text.Encoding]::UTF8", L"[Text.Encoding]::UTF8", L"[System.Text.UTF8Encoding]::new()",
        L"New-Object System.Text.UTF8Encoding", L"New-Object Text.UTF8Encoding",
    };
    static const WCHAR *const preferences[] =
    {
        L"$ErrorActionPreference", L"$ProgressPreference", L"$WarningPreference", L"$VerbosePreference",
        L"$InformationPreference", L"$DebugPreference",
    };
    enum { TARGET_NONE, TARGET_ENCODING, TARGET_PREFERENCE } target = TARGET_NONE;
    const WCHAR *start = parser->ptr, *end;
    BOOL error_preference = FALSE;
    unsigned int i;

    for (;;)
    {
        WCHAR *str;
        BOOL last;

        while (is_blank( *start )) start++;
        end = start + wcscspn( start, L"=;\r\n" );
        parser->ptr = end;
        last = *end != '=';
        while (end > start && is_blank( end[-1] )) end--;
        str = xwcsndup( start, end - start );

        if (last)
        {
            BOOL valid = FALSE;

            if (target == TARGET_ENCODING)
            {
                for (i = 0; i < ARRAY_SIZE(encodings); i++) if (!wcsicmp( str, encodings[i] )) valid = TRUE;
            }
            else if (target == TARGET_PREFERENCE)
            {
                size_t len = wcslen( str );

                if (len > 2 && (str[0] == '\'' || str[0] == '"') && str[len - 1] == str[0])
                {
                    str[len - 1] = 0;
                    cmd->action = get_error_action( str + 1 );
                    valid = cmd->action != ERROR_ACTION_DEFAULT;
                }
            }
            free( str );
            if (valid)
            {
                if (target == TARGET_ENCODING) cmd->type = COMMAND_SET_ENCODING;
                else if (error_preference) cmd->type = COMMAND_SET_ERROR_ACTION;
            }
            next_token( parser );
            return valid;
        }

        if (!wcsicmp( str, L"[System.Console]::OutputEncoding" ) || !wcsicmp( str, L"[Console]::OutputEncoding" ))
        {
            target = TARGET_ENCODING;
            cmd->output_utf8 = TRUE;
        }
        else if (!wcsicmp( str, L"[System.Console]::InputEncoding" ) || !wcsicmp( str, L"[Console]::InputEncoding" ))
        {
            target = TARGET_ENCODING;
            cmd->input_utf8 = TRUE;
        }
        else if (!wcsicmp( str, L"$OutputEncoding" )) target = TARGET_ENCODING;
        else
        {
            for (i = 0; i < ARRAY_SIZE(preferences); i++) if (!wcsicmp( str, preferences[i] )) break;
            if (i == ARRAY_SIZE(preferences) || target != TARGET_NONE)
            {
                free( str );
                return FALSE;
            }
            target = TARGET_PREFERENCE;
            error_preference = !i;
        }
        free( str );
        start = parser->ptr + 1;
    }
}

/* on success the current token is the end of the statement */
static BOOL parse_statement( struct parser *parser, struct command *cmd )
{
    const WCHAR *start;

    while (is_blank( *parser->ptr )) parser->ptr++;
    start = parser->ptr;
    if (*start == '$' || *start == '[') return parse_assignment( parser, cmd );

    next_token( parser );
    if (is_end_of_statement( parser )) return TRUE;

    if (parser->token == TOKEN_STRING)
    {
        cmd->type = COMMAND_WRITE;
        add_string( &cmd->args, token_dup( parser ));
        next_token( parser );
        return is_end_of_statement( parser );
    }

    if (parser->token == TOKEN_OPEN)  /* (Get-CimInstance class).property */
    {
        next_token( parser );
        if (!is_query_command( parser, &cmd->cim ) || !parse_query( parser, cmd )) return FALSE;
        if (parser->token != TOKEN_CLOSE || *parser->ptr != '.') return FALSE;
        parser->ptr++;
        if (next_token( parser ) != TOKEN_WORD || !parser->text.len) return FALSE;
        if (wcspbrk( parser->text.str, L".*?[]:+-/=%" )) return FALSE;
        cmd->value = token_dup( parser );
        cmd->format = FORMAT_VALUE;
        cmd->expression = TRUE;
        next_token( parser );
        return check_properties( cmd ) && is_end_of_statement( parser );
    }

    if (is_query_command( parser, &cmd->cim ))
        return parse_query( parser, cmd ) && parse_pipeline( parser, cmd ) && is_end_of_statement( parser );

    if (parser->token != TOKEN_WORD) return FALSE;

    if (!wcsicmp( parser->text.str, L"exit" ))
    {
        cmd->type = COMMAND_EXIT;
        if (next_token( parser ) == TOKEN_WORD)
        {
            WCHAR *end;
            cmd->code = wcstol( parser->text.str, &end, 10 );
            if (*end) return FALSE;
            next_token( parser );
        }
        return is_end_of_statement( parser );
    }

    if (!wcsicmp( parser->text.str, L"echo" ) || !wcsicmp( parser->text.str, L"write" ) ||
        !wcsicmp( parser->text.str, L"Write-Output" ))
        cmd->type = COMMAND_WRITE;
    else if (!wcsicmp( parser->text.str, L"Write-Host" ))
        cmd->type = COMMAND_WRITE_HOST;
    else
        return FALSE;

    next_token( parser );
    while (is_value( parser ))
    {
        if (is_parameter( parser )) return FALSE;
        add_string( &cmd->args, token_dup( parser ));
        if (next_token( parser ) != TOKEN_COMMA) continue;
        next_token_skip_newlines( parser );
        if (!is_value( parser )) return FALSE;
    }
    if (!cmd->args.count && cmd->type == COMMAND_WRITE) return FALSE;  /* asks for a value */
    return is_end_of_statement( parser );
}

/***********************************************************************
 * Queries
 */

struct property
{
    WCHAR  *name;
    VARIANT value;
    CIMTYPE type;
};

struct object
{
    struct property *props;
    unsigned int     count;
};

static void free_object( struct object *obj )
{
    unsigned int i;

    for (i = 0; i < obj->count; i++)
    {
        free( obj->props[i].name );
        VariantClear( &obj->props[i].value );
    }
    free( obj->props );
}

static struct property *find_property( const struct object *obj, const WCHAR *name )
{
    unsigned int i;
    for (i = 0; i < obj->count; i++) if (!wcsicmp( obj->props[i].name, name )) return &obj->props[i];
    return NULL;
}

static struct property *add_property( struct object *obj, const WCHAR *name )
{
    struct property *prop;

    obj->props = xrealloc( obj->props, (obj->count + 1) * sizeof(*obj->props) );
    prop = &obj->props[obj->count++];
    prop->name = xwcsndup( name, wcslen( name ) );
    prop->type = CIM_EMPTY;
    VariantInit( &prop->value );
    return prop;
}

static BOOL get_object( IWbemClassObject *class_obj, const struct strings *select, struct object *ret )
{
    struct object obj = {0};
    unsigned int i;
    HRESULT hr;

    if ((hr = IWbemClassObject_BeginEnumeration( class_obj, WBEM_FLAG_NONSYSTEM_ONLY )) != S_OK) return FALSE;
    for (;;)
    {
        struct property *prop;
        BSTR name = NULL;
        CIMTYPE type = 0;
        VARIANT value;

        VariantInit( &value );
        if ((hr = IWbemClassObject_Next( class_obj, 0, &name, &value, &type, NULL )) != S_OK) break;
        prop = add_property( &obj, name );
        prop->type = type;
        prop->value = value;
        SysFreeString( name );
    }
    IWbemClassObject_EndEnumeration( class_obj );
    if (FAILED(hr))
    {
        free_object( &obj );
        return FALSE;
    }

    if (!select->count) *ret = obj;
    else
    {
        memset( ret, 0, sizeof(*ret) );
        for (i = 0; i < select->count; i++)
        {
            struct property *src = find_property( &obj, select->str[i] );
            /* missing properties are kept, with a null value */
            struct property *dst = add_property( ret, src ? src->name : select->str[i] );

            if (!src)
            {
                FIXME( "property %s not found\n", debugstr_w(select->str[i]) );
                continue;
            }
            dst->type = src->type;
            VariantCopy( &dst->value, &src->value );
        }
        free_object( &obj );
    }
    return TRUE;
}

static HRESULT open_query( const struct command *cmd, IWbemServices **services, IEnumWbemClassObject **result )
{
    static BOOL initialized;
    struct buffer query = {0};
    IWbemLocator *locator;
    BSTR str, lang;
    HRESULT hr;

    if (!initialized)
    {
        CoInitializeEx( NULL, COINIT_MULTITHREADED );
        CoInitializeSecurity( NULL, -1, NULL, NULL, RPC_C_AUTHN_LEVEL_DEFAULT,
                              RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE, NULL );
        initialized = TRUE;
    }

    if (cmd->query)
    {
        append( &query, cmd->query );
    }
    else
    {
        append( &query, L"SELECT * FROM " );
        append( &query, cmd->class );
        if (cmd->filter)
        {
            append( &query, L" WHERE " );
            append( &query, cmd->filter );
        }
    }

    hr = CoCreateInstance( &CLSID_WbemLocator, NULL, CLSCTX_INPROC_SERVER, &IID_IWbemLocator, (void **)&locator );
    if (hr == S_OK)
    {
        str = SysAllocString( cmd->namespace ? cmd->namespace : L"ROOT\\CIMV2" );
        hr = IWbemLocator_ConnectServer( locator, str, NULL, NULL, NULL, 0, NULL, NULL, services );
        SysFreeString( str );
        IWbemLocator_Release( locator );
    }
    if (hr == S_OK)
    {
        /* an unknown class is reported when retrieving the first object */
        lang = SysAllocString( L"WQL" );
        str = SysAllocString( query.str );
        hr = IWbemServices_ExecQuery( *services, lang, str, WBEM_FLAG_RETURN_IMMEDIATELY | WBEM_FLAG_FORWARD_ONLY,
                                      NULL, result );
        SysFreeString( str );
        SysFreeString( lang );
        if (hr != S_OK) IWbemServices_Release( *services );
    }
    TRACE( "%s returned %#lx\n", debugstr_w(query.str), hr );
    free( query.str );
    return hr;
}

/***********************************************************************
 * Output
 */

/* parse a yyyymmddHHMMSS.mmmmmm+UUU string, returns the UTC time */
static BOOL parse_datetime( const WCHAR *str, ULONGLONG *ret )
{
    int year, month, day, hour, minute, second, usec, offset;
    SYSTEMTIME st = {0};
    ULARGE_INTEGER time;
    FILETIME ft;
    WCHAR sign;

    if (wcslen( str ) != 25) return FALSE;
    if (swscanf( str, L"%4d%2d%2d%2d%2d%2d.%6d%c%3d", &year, &month, &day, &hour, &minute, &second,
                 &usec, &sign, &offset ) != 9) return FALSE;
    if (sign != '+' && sign != '-') return FALSE;
    st.wYear   = year;
    st.wMonth  = month;
    st.wDay    = day;
    st.wHour   = hour;
    st.wMinute = minute;
    st.wSecond = second;
    if (!SystemTimeToFileTime( &st, &ft )) return FALSE;
    time.u.LowPart  = ft.dwLowDateTime;
    time.u.HighPart = ft.dwHighDateTime;
    time.QuadPart += usec * 10;
    if (sign == '+') time.QuadPart -= (ULONGLONG)offset * 60 * 10000000;
    else time.QuadPart += (ULONGLONG)offset * 60 * 10000000;
    *ret = time.QuadPart;
    return TRUE;
}

static void append_datetime( struct buffer *buf, ULONGLONG time, DWORD date_flags )
{
    SYSTEMTIME utc, local;
    WCHAR str[128];
    FILETIME ft;

    ft.dwLowDateTime  = time;
    ft.dwHighDateTime = time >> 32;
    FileTimeToSystemTime( &ft, &utc );
    SystemTimeToTzSpecificLocalTime( NULL, &utc, &local );
    if (GetDateFormatW( LOCALE_USER_DEFAULT, date_flags, &local, NULL, str, ARRAY_SIZE(str) )) append( buf, str );
    append( buf, L" " );
    if (GetTimeFormatW( LOCALE_USER_DEFAULT, 0, &local, NULL, str, ARRAY_SIZE(str) )) append( buf, str );
}

static void append_json_string( struct buffer *buf, const WCHAR *str )
{
    WCHAR tmp[8];

    append( buf, L"\"" );
    for (; *str; str++)
    {
        switch (*str)
        {
        case '"':  append( buf, L"\\\"" ); break;
        case '\\': append( buf, L"\\\\" ); break;
        case '\b': append( buf, L"\\b" ); break;
        case '\f': append( buf, L"\\f" ); break;
        case '\n': append( buf, L"\\n" ); break;
        case '\r': append( buf, L"\\r" ); break;
        case '\t': append( buf, L"\\t" ); break;
        default:
            if (*str < ' ' || wcschr( L"<>&'\x0085\x2028\x2029", *str ))
            {
                swprintf( tmp, ARRAY_SIZE(tmp), L"\\u%04x", *str );
                append( buf, tmp );
            }
            else append_len( buf, str, 1 );
            break;
        }
    }
    append( buf, L"\"" );
}

static void append_scalar( struct buffer *buf, const VARIANT *value, CIMTYPE type, BOOL cim, BOOL json )
{
    WCHAR str[64];
    ULONGLONG time;

    str[0] = 0;
    switch (V_VT( value ))
    {
    case VT_EMPTY:
    case VT_NULL:
        if (json) append( buf, L"null" );
        return;
    case VT_BSTR:
        /* Get-WmiObject returns the original string */
        if (type == CIM_DATETIME && cim && V_BSTR( value ) && parse_datetime( V_BSTR( value ), &time ))
        {
            if (!json) append_datetime( buf, time, DATE_SHORTDATE );
            else
            {
                swprintf( str, ARRAY_SIZE(str), L"\"\\/Date(%I64d)\\/\"",
                          ((LONGLONG)time - 116444736000000000) / 10000 );
                append( buf, str );
            }
        }
        /* 64-bit integers are returned as strings */
        else if (json && type != CIM_SINT64 && type != CIM_UINT64)
            append_json_string( buf, V_BSTR( value ) ? V_BSTR( value ) : L"" );
        else if (V_BSTR( value )) append( buf, V_BSTR( value ));
        return;
    case VT_BOOL:
        if (json) append( buf, V_BOOL( value ) ? L"true" : L"false" );
        else append( buf, V_BOOL( value ) ? L"True" : L"False" );
        return;
    case VT_I1:  swprintf( str, ARRAY_SIZE(str), L"%d", V_I1( value )); break;
    case VT_UI1: swprintf( str, ARRAY_SIZE(str), L"%u", V_UI1( value )); break;
    case VT_I2:  swprintf( str, ARRAY_SIZE(str), L"%d", V_I2( value )); break;
    case VT_UI2: swprintf( str, ARRAY_SIZE(str), L"%u", V_UI2( value )); break;
    case VT_I4:
        /* unsigned integers are returned as signed */
        if (type == CIM_UINT32) swprintf( str, ARRAY_SIZE(str), L"%u", V_I4( value ));
        else swprintf( str, ARRAY_SIZE(str), L"%d", V_I4( value ));
        break;
    case VT_UI4: swprintf( str, ARRAY_SIZE(str), L"%u", V_UI4( value )); break;
    case VT_R4:  swprintf( str, ARRAY_SIZE(str), L"%.7g", V_R4( value )); break;
    case VT_R8:  swprintf( str, ARRAY_SIZE(str), L"%.15g", V_R8( value )); break;
    default:
        FIXME( "unhandled type %#x\n", V_VT( value ));
        if (json) append( buf, L"null" );
        return;
    }
    append( buf, str );
}

static LONG get_array_count( const VARIANT *value )
{
    LONG lower, upper;

    if (SafeArrayGetLBound( V_ARRAY( value ), 1, &lower ) != S_OK) return 0;
    if (SafeArrayGetUBound( V_ARRAY( value ), 1, &upper ) != S_OK) return 0;
    return upper - lower + 1;
}

static void append_array_element( struct buffer *buf, const struct property *prop, LONG index, BOOL cim, BOOL json )
{
    VARIANT value;
    LONG lower = 0;

    VariantInit( &value );
    SafeArrayGetLBound( V_ARRAY( &prop->value ), 1, &lower );
    index += lower;
    if (SafeArrayGetElement( V_ARRAY( &prop->value ), &index, &V_I4( &value )) == S_OK)
        V_VT( &value ) = V_VT( &prop->value ) & VT_TYPEMASK;
    append_scalar( buf, &value, prop->type & ~CIM_FLAG_ARRAY, cim, json );
    VariantClear( &value );
}

static void append_text_value( struct buffer *buf, const struct property *prop, BOOL cim )
{
    LONG i, count;

    if (!(V_VT( &prop->value ) & VT_ARRAY))
    {
        append_scalar( buf, &prop->value, prop->type, cim, FALSE );
        return;
    }
    count = get_array_count( &prop->value );
    append( buf, L"{" );
    for (i = 0; i < count && i < 4; i++)
    {
        if (i) append( buf, L", " );
        append_array_element( buf, prop, i, cim, FALSE );
    }
    append( buf, count > 4 ? L"...}" : L"}" );
}

static void format_list( struct buffer *buf, const struct command *cmd, const struct object *objects, unsigned int count )
{
    unsigned int i, j, props = cmd->list.count;
    size_t width;

    if (!count) return;
    append( buf, L"\r\n\r\n" );
    for (i = 0; i < count; i++)
    {
        const struct object *obj = &objects[i];
        const struct property *prop;

        if (!cmd->list.count) props = obj->count;
#define GET_PROP(n) (cmd->list.count ? find_property( obj, cmd->list.str[n] ) : &obj->props[n])
        for (j = width = 0; j < props; j++)
            if ((prop = GET_PROP(j))) width = max( width, wcslen( prop->name ));
        for (j = 0; j < props; j++)
        {
            if (!(prop = GET_PROP(j))) continue;
            append( buf, prop->name );
            append_spaces( buf, width - wcslen( prop->name ));
            append( buf, L" : " );
            append_text_value( buf, prop, cmd->cim );
            append( buf, L"\r\n" );
        }
#undef GET_PROP
        append( buf, L"\r\n" );
    }
    append( buf, L"\r\n\r\n" );
}

static void json_newline( struct buffer *buf, const struct command *cmd, unsigned int level )
{
    if (cmd->compress) return;
    append( buf, L"\r\n" );
    append_spaces( buf, level * 4 );
}

static void format_json( struct buffer *buf, const struct command *cmd, const struct object *objects, unsigned int count )
{
    unsigned int i, j, level = count > 1;
    LONG k, elements;

    if (!count) return;
    if (count > 1) append( buf, L"[" );
    for (i = 0; i < count; i++)
    {
        if (i) append( buf, L"," );
        if (count > 1) json_newline( buf, cmd, 1 );
        append( buf, L"{" );
        for (j = 0; j < objects[i].count; j++)
        {
            const struct property *prop = &objects[i].props[j];

            if (j) append( buf, L"," );
            json_newline( buf, cmd, level + 1 );
            append_json_string( buf, prop->name );
            append( buf, cmd->compress ? L":" : L":  " );
            if (!(V_VT( &prop->value ) & VT_ARRAY))
            {
                append_scalar( buf, &prop->value, prop->type, cmd->cim, TRUE );
                continue;
            }
            append( buf, L"[" );
            elements = get_array_count( &prop->value );
            for (k = 0; k < elements; k++)
            {
                if (k) append( buf, L"," );
                json_newline( buf, cmd, level + 2 );
                append_array_element( buf, prop, k, cmd->cim, TRUE );
            }
            if (elements) json_newline( buf, cmd, level + 1 );
            append( buf, L"]" );
        }
        json_newline( buf, cmd, level );
        append( buf, L"}" );
    }
    if (count > 1)
    {
        json_newline( buf, cmd, 0 );
        append( buf, L"]" );
    }
    append( buf, L"\r\n" );
}

static void format_value( struct buffer *buf, const struct command *cmd, const struct object *objects, unsigned int count )
{
    const struct property *prop;
    LONG j, elements;
    unsigned int i;
    ULONGLONG time;

    for (i = 0; i < count; i++)
    {
        if (!(prop = find_property( &objects[i], cmd->value ))) continue;
        if (V_VT( &prop->value ) == VT_NULL || V_VT( &prop->value ) == VT_EMPTY) continue;
        if (V_VT( &prop->value ) & VT_ARRAY)
        {
            elements = get_array_count( &prop->value );
            for (j = 0; j < elements; j++)
            {
                append_array_element( buf, prop, j, cmd->cim, FALSE );
                append( buf, L"\r\n" );
            }
            continue;
        }
        if (prop->type == CIM_DATETIME && cmd->cim && V_VT( &prop->value ) == VT_BSTR &&
            parse_datetime( V_BSTR( &prop->value ), &time ))
        {
            /* a date by itself uses the long format */
            append( buf, L"\r\n" );
            append_datetime( buf, time, DATE_LONGDATE );
            append( buf, L"\r\n" );
        }
        else append_scalar( buf, &prop->value, prop->type, cmd->cim, FALSE );
        append( buf, L"\r\n" );
    }
}

static void report_error( const struct command *cmd, HRESULT hr )
{
    enum error_action action = cmd->action ? cmd->action : error_action;
    struct buffer buf = {0};
    WCHAR str[32];

    /* evaluating an expression succeeds even if the command inside it failed */
    exit_code = !cmd->expression;
    if (action == ERROR_ACTION_STOP)
    {
        exit_code = 1;
        stopped = TRUE;
    }
    else if (action == ERROR_ACTION_SILENT) return;

    append( &buf, cmd->cim ? L"Get-CimInstance : " : L"Get-WmiObject : " );
    switch (hr)
    {
    case WBEM_E_INVALID_NAMESPACE:
        append( &buf, L"Invalid namespace" );
        break;
    case DISP_E_MEMBERNOTFOUND:
        append( &buf, L"Property \"" );
        append( &buf, cmd->value );
        append( &buf, L"\" cannot be found" );
        break;
    case WBEM_E_NOT_FOUND:
    case WBEM_E_INVALID_CLASS:
        append( &buf, L"Invalid class" );
        break;
    case WBEM_E_INVALID_QUERY:
        append( &buf, L"Invalid query" );
        break;
    default:
        swprintf( str, ARRAY_SIZE(str), L"Error 0x%08x", hr );
        append( &buf, str );
        break;
    }
    if (cmd->class)
    {
        append( &buf, L" \"" );
        append( &buf, cmd->class );
        append( &buf, L"\"" );
    }
    append( &buf, L"\r\n" );
    write_handle( STD_ERROR_HANDLE, buf.str, buf.len );
    free( buf.str );
}

static void run_query( const struct command *cmd )
{
    struct object *objects = NULL;
    IEnumWbemClassObject *result;
    unsigned int i, count = 0;
    struct buffer buf = {0};
    IWbemClassObject *obj;
    IWbemServices *services;
    HRESULT hr;
    ULONG ret;

    if ((hr = open_query( cmd, &services, &result )) != S_OK)
    {
        report_error( cmd, hr );
        return;
    }

    while (count < cmd->first)
    {
        BOOL valid;

        hr = IEnumWbemClassObject_Next( result, WBEM_INFINITE, 1, &obj, &ret );
        if (hr != S_OK || !ret) break;
        objects = xrealloc( objects, (count + 1) * sizeof(*objects) );
        if ((valid = get_object( obj, &cmd->select, &objects[count] ))) count++;
        IWbemClassObject_Release( obj );
        if (!valid)
        {
            hr = WBEM_E_FAILED;
            break;
        }
    }
    IEnumWbemClassObject_Release( result );
    IWbemServices_Release( services );

    if (cmd->value && count && SUCCEEDED(hr) && !find_property( &objects[0], cmd->value ))
    {
        FIXME( "property %s not found\n", debugstr_w(cmd->value) );
        if (!cmd->expression) hr = DISP_E_MEMBERNOTFOUND;
    }

    if (FAILED(hr)) report_error( cmd, hr );
    else
    {
        exit_code = 0;
        switch (cmd->format)
        {
        case FORMAT_LIST:  format_list( &buf, cmd, objects, count ); break;
        case FORMAT_JSON:  format_json( &buf, cmd, objects, count ); break;
        case FORMAT_VALUE: format_value( &buf, cmd, objects, count ); break;
        default: break;
        }
        write_handle( STD_OUTPUT_HANDLE, buf.str, buf.len );
    }

    for (i = 0; i < count; i++) free_object( &objects[i] );
    free( objects );
    free( buf.str );
}

/* returns FALSE when exiting */
static BOOL run_command( const struct command *cmd )
{
    struct buffer buf = {0};
    unsigned int i;

    switch (cmd->type)
    {
    case COMMAND_NONE:
        break;
    case COMMAND_WRITE:
    case COMMAND_WRITE_HOST:
        for (i = 0; i < cmd->args.count; i++)
        {
            append( &buf, cmd->args.str[i] );
            append( &buf, cmd->type == COMMAND_WRITE || i == cmd->args.count - 1 ? L"\r\n" : L" " );
        }
        if (!cmd->args.count) append( &buf, L"\r\n" );
        write_handle( STD_OUTPUT_HANDLE, buf.str, buf.len );
        free( buf.str );
        exit_code = 0;
        break;
    case COMMAND_QUERY:
        run_query( cmd );
        break;
    case COMMAND_SET_ENCODING:
        if (cmd->input_utf8) input_cp = CP_UTF8;
        if (cmd->output_utf8) output_cp = CP_UTF8;
        exit_code = 0;
        break;
    case COMMAND_SET_ERROR_ACTION:
        error_action = cmd->action;
        exit_code = 0;
        break;
    case COMMAND_EXIT:
        exit_code = cmd->code;
        return FALSE;
    }
    return TRUE;
}

/* returns FALSE when exiting */
static BOOL run_script( const WCHAR *script )
{
    struct parser parser = { script };
    struct command *commands = NULL;
    unsigned int i, count = 0;
    BOOL ret = TRUE;

    TRACE( "%s\n", debugstr_w(script) );

    do
    {
        commands = xrealloc( commands, (count + 1) * sizeof(*commands) );
        memset( &commands[count], 0, sizeof(*commands) );
        if (!parse_statement( &parser, &commands[count++] ))
        {
            FIXME( "unsupported command %s\n", debugstr_w(script) );
            goto done;
        }
    } while (parser.token != TOKEN_END);

    stopped = FALSE;
    for (i = 0; i < count && ret && !stopped; i++) ret = run_command( &commands[i] );

done:
    for (i = 0; i < count; i++) free_command( &commands[i] );
    free( commands );
    free( parser.text.str );
    return ret;
}

/* check if a script continues on the next line. This has to handle any valid script, since the
 * following lines must not be executed by themselves even if the script isn't supported. */
static BOOL is_incomplete( const WCHAR *str )
{
    unsigned int depth = 0;
    WCHAR last = 0;

    while (*str)
    {
        WCHAR c = *str++, quote = 0;

        if (c == '\r' || c == '\n' || is_blank( c )) continue;
        if (c == '#' && (!last || is_delimiter( str[-2] ) || wcschr( L"{}", str[-2] )))
        {
            while (*str && *str != '\n') str++;
            continue;
        }
        if (c == '<' && *str == '#')
        {
            if (!(str = wcsstr( str, L"#>" ))) return TRUE;
            str += 2;
            continue;
        }
        if (c == '`')
        {
            if (!*str || *str == '\r' || *str == '\n') last = c;
            else last = *str++;
            if (!*str && last == c) return TRUE;
            continue;
        }
        if (c == '\'' || (c >= 0x2018 && c <= 0x201b)) quote = '\'';
        else if (c == '"' || (c >= 0x201c && c <= 0x201e)) quote = '"';

        if (quote && last == '@' && str[-2] == '@')  /* here-string, ends with a quote at the start of a line */
        {
            const WCHAR end[] = { '\n', quote, '@', 0 };
            if (!(str = wcsstr( str, end ))) return TRUE;
            str += 3;
        }
        else if (quote)
        {
            for (;; str++)
            {
                if (!*str) return TRUE;
                if (quote == '"' && *str == '`' && str[1]) str++;
                else if (*str == quote || (quote == '\'' ? *str >= 0x2018 && *str <= 0x201b
                                                         : *str >= 0x201c && *str <= 0x201e))
                {
                    if (str[1] != *str) break;
                    str++;
                }
            }
            str++;
        }
        else if (wcschr( L"({[", c )) depth++;
        else if (wcschr( L")}]", c ) && depth) depth--;
        last = c;
    }
    return depth || (last && wcschr( L"|,=", last ));
}

/* run commands from standard input, one line at a time */
static void run_stdin(void)
{
    HANDLE handle = GetStdHandle( STD_INPUT_HANDLE );
    size_t len = 0, size = 0, pos = 0;
    BOOL eof = FALSE, ret = TRUE;
    struct buffer script = {0};
    char *data = NULL, *end;
    DWORD count;

    while (ret)
    {
        if ((end = len > pos ? memchr( data + pos, '\n', len - pos ) : NULL) || (eof && len))
        {
            size_t line_len = end ? end - data : len;
            int wlen = MultiByteToWideChar( input_cp, 0, data, line_len, NULL, 0 );
            WCHAR *line = xrealloc( NULL, (wlen + 1) * sizeof(WCHAR) );
            BOOL block = script.len != 0;

            MultiByteToWideChar( input_cp, 0, data, line_len, line, wlen );
            line[wlen] = 0;
            if (wlen && line[wlen - 1] == '\r') line[--wlen] = 0;
            if (block) append( &script, L"\n" );
            append_len( &script, line, wlen );
            /* once a script continues on the next line, it is only run after an empty line */
            if (block ? !wlen : !is_incomplete( script.str ))
            {
                if (wcslen( script.str ) == script.len) ret = run_script( script.str );
                else FIXME( "null character in script\n" );
                script.len = 0;
            }
            free( line );
            if (end) line_len++;
            len -= line_len;
            memmove( data, data + line_len, len );
            pos = 0;
            continue;
        }
        if (eof) break;
        pos = len;
        if (size - len < 4096)
        {
            size = max( size * 2, 8192 );
            data = xrealloc( data, size );
        }
        if (!ReadFile( handle, data + len, size - len, &count, NULL ) || !count) eof = TRUE;
        else len += count;
    }
    if (ret && script.len)
    {
        if (wcslen( script.str ) == script.len) run_script( script.str );
        else FIXME( "null character in script\n" );
    }
    free( script.str );
    free( data );
}

/* decode a base64 UTF-16 string */
static WCHAR *decode_command( const WCHAR *str )
{
    static const WCHAR chars[] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    BYTE *data = xrealloc( NULL, wcslen( str ) + sizeof(WCHAR) );
    unsigned int bits = 0, value = 0;
    size_t len = 0;
    const WCHAR *p;

    for (; *str && *str != '='; str++)
    {
        if (iswspace( *str )) continue;
        if (!(p = wcschr( chars, *str )))
        {
            free( data );
            return NULL;
        }
        value = (value << 6) | (p - chars);
        bits += 6;
        if (bits < 8) continue;
        bits -= 8;
        data[len++] = value >> bits;
        value &= (1 << bits) - 1;
    }
    if (len % sizeof(WCHAR))
    {
        free( data );
        return NULL;
    }
    *(WCHAR *)(data + len) = 0;
    if (wcslen( (WCHAR *)data ) != len / sizeof(WCHAR))  /* embedded nulls */
    {
        free( data );
        return NULL;
    }
    return (WCHAR *)data;
}

static BOOL match_option( const WCHAR *arg, const WCHAR *name, unsigned int min_len )
{
    size_t len = wcslen( arg );
    return len >= min_len && len <= wcslen( name ) && !wcsnicmp( arg, name, len );
}

int __cdecl wmain( int argc, WCHAR *argv[] )
{
    static const struct
    {
        const WCHAR *name;
        unsigned int min_len;
        BOOL         has_value;
        BOOL         text_only;
    }
    options[] =
    {
        { L"NoProfile",       3 },
        { L"NoLogo",          3 },
        { L"NoExit",          3 },
        { L"NonInteractive",  4 },
        { L"Sta",             3 },
        { L"Mta",             3 },
        { L"ExecutionPolicy", 2, TRUE },
        { L"ep",              2, TRUE },
        { L"InputFormat",     1, TRUE, TRUE },
        { L"if",              2, TRUE, TRUE },
        { L"OutputFormat",    1, TRUE, TRUE },
        { L"of",              2, TRUE, TRUE },
        { L"WindowStyle",     1, TRUE },
        { L"Version",         1, TRUE },
    };
    struct buffer script = {0};
    unsigned int j;
    int i;

    for (i = 0; i < argc; i++) TRACE( "argv[%d] %s\n", i, debugstr_w(argv[i]) );

    if (!(input_cp = GetConsoleCP())) input_cp = GetOEMCP();
    if (!(output_cp = GetConsoleOutputCP())) output_cp = GetOEMCP();

    for (i = 1; i < argc; i++)
    {
        const WCHAR *arg = argv[i];

        if (*arg != '-' && *arg != '/') break;  /* the rest is the command */
        arg++;
        if (arg[0] == '-') arg++;

        if (match_option( arg, L"Command", 1 ))
        {
            if (++i < argc && !wcscmp( argv[i], L"-" ))
            {
                run_stdin();
                return exit_code;
            }
            break;
        }
        if (match_option( arg, L"EncodedCommand", 1 ) || match_option( arg, L"ec", 2 ))
        {
            WCHAR *command = i + 1 < argc ? decode_command( argv[i + 1] ) : NULL;

            if (!command)
            {
                FIXME( "invalid encoded command\n" );
                return 1;
            }
            run_script( command );
            free( command );
            return exit_code;
        }
        for (j = 0; j < ARRAY_SIZE(options); j++)
            if (match_option( arg, options[j].name, options[j].min_len )) break;
        if (j == ARRAY_SIZE(options))
        {
            FIXME( "unsupported option %s\n", debugstr_w(argv[i]) );
            return 0;
        }
        if (options[j].has_value) i++;
        if (options[j].text_only && i < argc && wcsicmp( argv[i], L"Text" ))
        {
            FIXME( "unsupported format %s\n", debugstr_w(argv[i]) );
            return 0;
        }
    }

    if (i >= argc)
    {
        FIXME( "interactive mode is not supported\n" );
        return 0;
    }

    for (; i < argc; i++)
    {
        append( &script, argv[i] );
        if (i < argc - 1) append( &script, L" " );
    }
    run_script( script.str );
    free( script.str );
    return exit_code;
}
