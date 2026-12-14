/* XC3-Setup.exe: starts python\pythonw.exe -m installer.gui with this exe's folder as the working directory.

   No console window. The two message strings come from the catalog (installer/text/<lang>.json, ids launcher.title and
   launcher.python_missing); tools/make_release.py writes them into launcher_text.h before it compiles this file.
   Build: llvm/bin/llvm-windres -I runtime -O coff launcher.rc -o launcher_rc.o, then
   llvm/bin/clang -O2 -mwindows launcher.c launcher_rc.o -o XC3-Setup.exe */
#include <windows.h>
#include <wchar.h>

#include "launcher_text.h"

#define PATH_CHARS (MAX_PATH * 2)

static const wchar_t *title_for_language(WORD langid)
{
    switch (langid & 0x3ff) {
    case 0x11: return LAUNCHER_TITLE_JA;
    case 0x0c: return LAUNCHER_TITLE_FR;
    case 0x07: return LAUNCHER_TITLE_DE;
    case 0x10: return LAUNCHER_TITLE_IT;
    case 0x0a: return LAUNCHER_TITLE_ES;
    case 0x13: return LAUNCHER_TITLE_NL;
    case 0x16: return LAUNCHER_TITLE_PT_BR;
    case 0x19: return LAUNCHER_TITLE_RU;
    case 0x12: return LAUNCHER_TITLE_KO;
    case 0x04: return ((langid >> 10) == 1 || (langid >> 10) == 3 || (langid >> 10) == 5)
                        ? LAUNCHER_TITLE_ZH_HANT : LAUNCHER_TITLE_ZH_HANS;
    default: return LAUNCHER_TITLE_EN;
    }
}

static const wchar_t *missing_python_for_language(WORD langid)
{
    switch (langid & 0x3ff) {
    case 0x11: return LAUNCHER_PYTHON_MISSING_JA;
    case 0x0c: return LAUNCHER_PYTHON_MISSING_FR;
    case 0x07: return LAUNCHER_PYTHON_MISSING_DE;
    case 0x10: return LAUNCHER_PYTHON_MISSING_IT;
    case 0x0a: return LAUNCHER_PYTHON_MISSING_ES;
    case 0x13: return LAUNCHER_PYTHON_MISSING_NL;
    case 0x16: return LAUNCHER_PYTHON_MISSING_PT_BR;
    case 0x19: return LAUNCHER_PYTHON_MISSING_RU;
    case 0x12: return LAUNCHER_PYTHON_MISSING_KO;
    case 0x04: return ((langid >> 10) == 1 || (langid >> 10) == 3 || (langid >> 10) == 5)
                        ? LAUNCHER_PYTHON_MISSING_ZH_HANT : LAUNCHER_PYTHON_MISSING_ZH_HANS;
    default: return LAUNCHER_PYTHON_MISSING_EN;
    }
}

static void fail(void)
{
    WORD langid = GetUserDefaultUILanguage();
    MessageBoxW(NULL, missing_python_for_language(langid), title_for_language(langid), MB_OK | MB_ICONERROR);
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command_line, int show)
{
    wchar_t folder[PATH_CHARS], python[PATH_CHARS], command[PATH_CHARS + 64];
    DWORD n = GetModuleFileNameW(NULL, folder, PATH_CHARS);
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    (void)instance; (void)previous; (void)command_line; (void)show;
    if (n == 0 || n >= PATH_CHARS) { fail(); return 1; }
    while (n > 0 && folder[n - 1] != L'\\') n--;
    folder[n > 0 ? n - 1 : 0] = 0;
    if (swprintf(python, PATH_CHARS, L"%ls\\python\\pythonw.exe", folder) < 0 ||
        GetFileAttributesW(python) == INVALID_FILE_ATTRIBUTES) { fail(); return 1; }
    if (swprintf(command, PATH_CHARS + 64, L"\"%ls\" -m installer.gui", python) < 0) { fail(); return 1; }
    if (!CreateProcessW(python, command, NULL, NULL, FALSE, 0, NULL, folder, &si, &pi)) { fail(); return 1; }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
