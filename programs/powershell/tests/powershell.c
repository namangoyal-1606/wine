/*
 * Tests for the powershell.exe subset implemented by Wine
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

#include <stdio.h>
#include <windows.h>

#include "wine/test.h"

#define UTF8_PREFIX "$OutputEncoding = [System.Console]::OutputEncoding = [System.Console]::InputEncoding = " \
                    "[System.Text.Encoding]::UTF8 ; "

static char output[65536], errors[4096];
static DWORD exit_code;

static DWORD read_all( HANDLE handle, char *buffer, DWORD size )
{
    DWORD count, len = 0;

    while (len < size - 1 && ReadFile( handle, buffer + len, size - 1 - len, &count, NULL ) && count) len += count;
    buffer[len] = 0;
    return len;
}

static BOOL run_powershell( const char *args, const char *input )
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE in_read, in_write, out_read, out_write, err_read, err_write;
    STARTUPINFOA si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    char cmdline[4096];
    DWORD count;
    BOOL ret;

    CreatePipe( &in_read, &in_write, &sa, 0 );
    CreatePipe( &out_read, &out_write, &sa, 0 );
    CreatePipe( &err_read, &err_write, &sa, 0 );
    SetHandleInformation( in_write, HANDLE_FLAG_INHERIT, 0 );
    SetHandleInformation( out_read, HANDLE_FLAG_INHERIT, 0 );
    SetHandleInformation( err_read, HANDLE_FLAG_INHERIT, 0 );
    si.dwFlags    = STARTF_USESTDHANDLES;
    si.hStdInput  = in_read;
    si.hStdOutput = out_write;
    si.hStdError  = err_write;

    sprintf( cmdline, "powershell.exe %s", args );
    ret = CreateProcessA( NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi );
    CloseHandle( in_read );
    CloseHandle( out_write );
    CloseHandle( err_write );
    output[0] = errors[0] = 0;
    if (ret)
    {
        if (input) WriteFile( in_write, input, strlen( input ), &count, NULL );
        CloseHandle( in_write );
        read_all( out_read, output, sizeof(output) );
        read_all( err_read, errors, sizeof(errors) );
        ok( !WaitForSingleObject( pi.hProcess, 60000 ), "wait failed\n" );
        GetExitCodeProcess( pi.hProcess, &exit_code );
        CloseHandle( pi.hProcess );
        CloseHandle( pi.hThread );
    }
    else CloseHandle( in_write );
    CloseHandle( out_read );
    CloseHandle( err_read );
    return ret;
}

#define check_output(a,b) check_output_(__LINE__,a,b)
static void check_output_( int line, const char *args, const char *expect )
{
    BOOL ret = run_powershell( args, NULL );
    ok_(__FILE__, line)( ret, "failed to run %s\n", args );
    ok_(__FILE__, line)( !strcmp( output, expect ), "%s: got %s\n", args, debugstr_a(output) );
    ok_(__FILE__, line)( !errors[0], "%s: got error %s\n", args, debugstr_a(errors) );
    ok_(__FILE__, line)( !exit_code, "%s: got exit code %lu\n", args, exit_code );
}

/* number of line breaks around the output isn't checked */
#define check_list(a,b) check_list_(__LINE__,a,b)
static void check_list_( int line, const char *args, const char *expect )
{
    BOOL ret = run_powershell( args, NULL );
    char *start = output, *end = output + strlen( output );

    ok_(__FILE__, line)( ret, "failed to run %s\n", args );
    ok_(__FILE__, line)( !strncmp( output, "\r\n\r\n", 4 ), "%s: got %s\n", args, debugstr_a(output) );
    ok_(__FILE__, line)( strlen( output ) > 8 && !strcmp( end - 8, "\r\n\r\n\r\n\r\n" ),
                         "%s: got %s\n", args, debugstr_a(output) );
    while (*start == '\r' || *start == '\n') start++;
    while (end > start && (end[-1] == '\r' || end[-1] == '\n')) *--end = 0;
    ok_(__FILE__, line)( !strcmp( start, expect ), "%s: got %s\n", args, debugstr_a(start) );
    ok_(__FILE__, line)( !errors[0], "%s: got error %s\n", args, debugstr_a(errors) );
}

static void test_output(void)
{
    check_output( "-NoProfile -Command echo abc", "abc\r\n" );
    check_output( "-NoProfile -Command \"echo 'a b' c; Write-Output d, 'e''f'\"", "a b\r\nc\r\nd\r\ne'f\r\n" );
    check_output( "-NoProfile -Command \"Write-Host a b\"", "a b\r\n" );
    check_output( "-NoProfile -Command \"'text'\"", "text\r\n" );
    check_output( "-NoProfile \"echo abc\"", "abc\r\n" );
    check_output( "-NoProfile -NoLogo -InputFormat Text -ExecutionPolicy Unrestricted -Command \""
                  UTF8_PREFIX "echo abc\"", "abc\r\n" );
    check_output( "-NoProfile -Command \"echo a # comment\"", "a\r\n" );
    /* echo abc */
    check_output( "-NoProfile -EncodedCommand ZQBjAGgAbwAgAGEAYgBjAA==", "abc\r\n" );

    check_output( "-NoProfile -Command \"echo a # x\recho b\"", "a\r\nb\r\n" );
    check_output( "-NoProfile -Command Write-Host", "\r\n" );

    run_powershell( "-NoProfile -Command \"echo a; exit 3; echo b\"", NULL );
    ok( !strcmp( output, "a\r\n" ), "got %s\n", debugstr_a(output) );
    ok( exit_code == 3, "got %lu\n", exit_code );
}

static void test_query(void)
{
    SYSTEM_INFO info;
    char expect[256], *p;

    check_list( "-NoProfile -Command \"Get-CimInstance Win32_OperatingSystem | select primary, OSType, NoSuchProperty | fl\"",
                "Primary        : True\r\nOSType         : 18\r\nNoSuchProperty : " );
    check_list( "-NoProfile -Command \"Get-CimInstance Win32_OperatingSystem | Select-Object -Property Primary,\n OSType | "
                "Format-List Primary\"", "Primary : True" );
    check_list( "-NoProfile -Command \"Get-WmiObject -Class Win32_OperatingSystem -Namespace root/cimv2 | fl OSType, NoSuchProperty\"",
                "OSType : 18" );
    check_list( "-NoProfile -Command \"gcim -Query 'SELECT Primary FROM Win32_OperatingSystem' | fl Primary\"",
                "Primary : True" );
    check_list( "-NoProfile -Command \"gcim Win32_OperatingSystem -Filter 'OSType=18' | fl OSType\"", "OSType : 18" );

    check_output( "-NoProfile -Command \"gcim Win32_OperatingSystem -Filter 'OSType=1' | fl OSType\"", "" );
    check_output( "-NoProfile -Command \"gcim Win32_OperatingSystem -Filter 'OSType=1' | select OSType | ConvertTo-Json\"", "" );
    check_output( "-NoProfile -Command \"(Get-CimInstance Win32_OperatingSystem).Primary\"", "True\r\n" );
    check_output( "-NoProfile -Command \"(Get-CimInstance Win32_OperatingSystem).NoSuchProperty\"", "" );
    check_output( "-NoProfile -Command \"gwmi Win32_OperatingSystem | select -ExpandProperty OSType\"", "18\r\n" );

    GetSystemInfo( &info );
    sprintf( expect, "%lu\r\n", info.dwNumberOfProcessors );
    check_output( "-NoProfile -Command \"(Get-WmiObject Win32_ComputerSystem).NumberOfLogicalProcessors\"", expect );

    check_output( "-NoProfile -Command \"Get-CimInstance Win32_OperatingSystem | select Primary, OSType, NoSuchProperty | "
                  "ConvertTo-Json -compress\"", "{\"Primary\":true,\"OSType\":18,\"NoSuchProperty\":null}\r\n" );
    check_output( "-NoProfile -Command \"Get-CimInstance Win32_OperatingSystem | select Primary, OSType | ConvertTo-Json\"",
                  "{\r\n    \"Primary\":  true,\r\n    \"OSType\":  18\r\n}\r\n" );

    /* 64-bit integers are numbers */
    run_powershell( "-NoProfile -Command \"gcim Win32_ComputerSystem | select TotalPhysicalMemory | ConvertTo-Json -Compress\"", NULL );
    p = strstr( output, "{\"TotalPhysicalMemory\":" );
    ok( p == output, "got %s\n", debugstr_a(output) );
    if (p) ok( p[23] >= '1' && p[23] <= '9', "got %s\n", debugstr_a(output) );

    /* dates are converted by Get-CimInstance only */
    run_powershell( "-NoProfile -Command \"gcim Win32_OperatingSystem | select LastBootUpTime | ConvertTo-Json -Compress\"", NULL );
    ok( !strncmp( output, "{\"LastBootUpTime\":\"\\/Date(", 26 ), "got %s\n", debugstr_a(output) );
    run_powershell( "-NoProfile -Command \"(gwmi Win32_OperatingSystem).LastBootUpTime\"", NULL );
    ok( strlen( output ) == 27 && output[14] == '.', "got %s\n", debugstr_a(output) );

    /* multiple objects */
    run_powershell( "-NoProfile -Command \"gcim Win32_Process | select ProcessId | ConvertTo-Json -Compress\"", NULL );
    ok( !strncmp( output, "[{\"ProcessId\":", 14 ), "got %s\n", debugstr_a(output) );
    ok( strlen( output ) > 4 && !strcmp( output + strlen( output ) - 4, "}]\r\n" ), "got %s\n", debugstr_a(output) );
    run_powershell( "-NoProfile -Command \"gcim Win32_Process | select ProcessId -First 2 | fl\"", NULL );
    p = strstr( output, "ProcessId : " );
    ok( p && (p = strstr( p, "\r\n\r\nProcessId : " )), "got %s\n", debugstr_a(output) );
    if (p) ok( !strstr( p + 5, "ProcessId : " ), "got %s\n", debugstr_a(output) );
}

static void test_errors(void)
{
    static const char *const commands[] =
    {
        "Get-CimInstance Win32_NoSuchClass | fl *",
        "Get-CimInstance Win32_OperatingSystem -Namespace root/nosuchnamespace | fl *",
        "gcim -Query 'SELECT * FROM Win32_NoSuchClass' | fl *",
    };
    static const char *const silent[] =
    {
        "gcim NoSuchClass -ErrorAction SilentlyContinue | fl *",
        "$ErrorActionPreference = 'SilentlyContinue'; gcim NoSuchClass | fl *",
    };
    static const char *const stop[] =
    {
        "gcim NoSuchClass -ErrorAction Stop | fl *",
        "$ErrorActionPreference = 'Stop'; gcim NoSuchClass | fl *",
        "$ErrorActionPreference = 'Stop'; (gcim NoSuchClass).Name",
    };
    char args[256];
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(commands); i++)
    {
        winetest_push_context( "%s", commands[i] );
        sprintf( args, "-NoProfile -Command \"%s\"", commands[i] );
        run_powershell( args, NULL );
        ok( !output[0], "got %s\n", debugstr_a(output) );
        ok( errors[0], "got no error\n" );
        ok( exit_code == 1, "got %lu\n", exit_code );
        winetest_pop_context();
    }

    /* only the error is reported, evaluating the expression succeeds */
    run_powershell( "-NoProfile -Command \"(Get-WmiObject NoSuchClass).Prop\"", NULL );
    ok( !output[0], "got %s\n", debugstr_a(output) );
    ok( errors[0], "got no error\n" );
    ok( !exit_code, "got %lu\n", exit_code );

    run_powershell( "-NoProfile -Command \"gcim NoSuchClass | fl *; exit\"", NULL );
    ok( errors[0], "got no error\n" );
    ok( !exit_code, "got %lu\n", exit_code );

    run_powershell( "-NoProfile -Command \"gcim NoSuchClass | fl *; echo a\"", NULL );
    ok( !strcmp( output, "a\r\n" ), "got %s\n", debugstr_a(output) );
    ok( errors[0], "got no error\n" );

    for (i = 0; i < ARRAY_SIZE(silent); i++)
    {
        winetest_push_context( "%s", silent[i] );
        sprintf( args, "-NoProfile -Command \"%s; echo a\"", silent[i] );
        run_powershell( args, NULL );
        ok( !strcmp( output, "a\r\n" ), "got %s\n", debugstr_a(output) );
        ok( !errors[0], "got %s\n", debugstr_a(errors) );
        winetest_pop_context();
    }
    for (i = 0; i < ARRAY_SIZE(stop); i++)
    {
        winetest_push_context( "%s", stop[i] );
        sprintf( args, "-NoProfile -Command \"%s; echo a\"", stop[i] );
        run_powershell( args, NULL );
        ok( !output[0], "got %s\n", debugstr_a(output) );
        ok( errors[0], "got no error\n" );
        ok( exit_code == 1, "got %lu\n", exit_code );
        winetest_pop_context();
    }

    /* a class without instances isn't an error */
    for (i = 0; i < 26; i++)
    {
        char root[] = "A:\\";
        root[0] += i;
        if (GetDriveTypeA( root ) == DRIVE_CDROM) break;
    }
    if (i == 26)
    {
        check_output( "-NoProfile -Command \"gcim Win32_CDROMDrive | select Name | fl\"", "" );
        check_output( "-NoProfile -Command \"(gwmi Win32_CDROMDrive).Name\"", "" );
    }
    else skip( "CD-ROM drive present\n" );
}

static void test_stdin(void)
{
    BOOL ret = run_powershell( "-NoProfile -NoLogo -InputFormat Text -NoExit -Command -",
                               UTF8_PREFIX "echo --###START###--abc--##ID##--; \r\n"
                               "(Get-CimInstance Win32_OperatingSystem).OSType\r\n"
                               "echo --###ENDCMD###--\r\n"
                               "exit\r\n"
                               "echo unreachable\r\n" );
    ok( ret, "failed to run\n" );
    ok( !strcmp( output, "--###START###--abc--##ID##--\r\n18\r\n--###ENDCMD###--\r\n" ), "got %s\n", debugstr_a(output) );
    ok( !errors[0], "got %s\n", debugstr_a(errors) );

    /* last line without line break */
    run_powershell( "-NoProfile -Command -", "echo a\r\necho b" );
    ok( !strcmp( output, "a\r\nb\r\n" ), "got %s\n", debugstr_a(output) );
}

static void test_stdin_blocks(void)
{
    static const struct { const char *input, *expect; } tests[] =
    {
        /* a block is only executed after an empty line */
        { "if ($false) {\r\necho bad\r\nexit\r\n}\r\n\r\necho a\r\n", "a\r\n" },
        { "foreach ($i in @()) {\necho bad\n}\n\necho a\n", "a\r\n" },
        { "$x = @'\r\necho bad\r\n'@\r\n\r\necho a\r\n", "a\r\n" },
        { "$x = \"\r\necho bad\r\n\"\r\n\r\necho a\r\n", "a\r\n" },
        { "<#\r\necho bad\r\n#>\r\n\r\necho a\r\n", "a\r\n" },
        { "echo a,\r\nb\r\n\r\necho c\r\n", "a\r\nb\r\nc\r\n" },
        { "gcim Win32_OperatingSystem |\r\nselect -ExpandProperty OSType\r\n\r\necho a\r\n", "18\r\na\r\n" },
        /* these aren't blocks */
        { "echo '{' \"(\" # [\r\necho a\r\n", "{\r\n(\r\na\r\n" },
    };
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(tests); i++)
    {
        winetest_push_context( "%s", debugstr_a(tests[i].input) );
        run_powershell( "-NoProfile -Command -", tests[i].input );
        ok( !strcmp( output, tests[i].expect ), "got %s\n", debugstr_a(output) );
        ok( !strstr( output, "bad" ), "got %s\n", debugstr_a(output) );
        winetest_pop_context();
    }
}

/* Wine must not return partial results for commands that it doesn't support */
static void test_unsupported(void)
{
    static const struct { const char *command, *expect; } tests[] =
    {
        { "Get-CimInstance Win32_OperatingSystem | where {$_.OSType -eq 1} | fl OSType", "" },
        { "echo a; echo $(1+1)", "a\r\n2\r\n" },
        { "(Get-CimInstance Win32_OperatingSystem).OSType + 1", "19\r\n" },
        { "(Get-CimInstance Win32_OperatingSystem).Primary.ToString()", "True\r\n" },
        { "echo \\\"$(1)\\\"", "1\r\n" },
        { "echo -- a", "a\r\n" },
        { "(gwmi Win32_OperatingSystem).__CLASS", "Win32_OperatingSystem\r\n" },
    };
    char args[256];
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(tests); i++)
    {
        winetest_push_context( "%s", tests[i].command );
        sprintf( args, "-NoProfile -Command \"%s\"", tests[i].command );
        run_powershell( args, NULL );
        todo_wine_if( tests[i].expect[0] )
        ok( !strcmp( output, tests[i].expect ), "got %s\n", debugstr_a(output) );
        if (winetest_platform_is_wine) ok( !output[0], "got partial output %s\n", debugstr_a(output) );
        ok( !errors[0], "got %s\n", debugstr_a(errors) );
        winetest_pop_context();
    }
}

START_TEST(powershell)
{
    if (!run_powershell( "-NoProfile -Command \"echo a\"", NULL ))
    {
        win_skip( "powershell is not available\n" );
        return;
    }
    test_output();
    test_query();
    test_errors();
    test_stdin();
    test_stdin_blocks();
    test_unsupported();
}
