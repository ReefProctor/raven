// A program with an icuuc.dll of its own beside it, and that library (OWN_LIBRARY).
#include <windows.h>

#ifdef OWN_LIBRARY
__declspec(dllexport) int __cdecl own_library(void)
{
	return 7;
}
#else
__declspec(dllimport) int __cdecl own_library(void);

int raven_entry(void)
{
	const HMODULE library = LoadLibraryW(L"icuuc.dll");
	if (!library || !GetProcAddress(library, "own_library"))
		return 1;
	return own_library() == 7 ? 0 : 2;
}
#endif
