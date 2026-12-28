#include <windows.h>

static int check(const char *path, const char *name, const char *system_path, const char *symbol, BOOL flags_first)
{
	HMODULE wrapper = LoadLibraryA(path);
	if (!wrapper || !GetProcAddress(wrapper, symbol))
		return 1;
	HMODULE system = flags_first ? LoadLibraryExA(name, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32) : LoadLibraryA(system_path);
	if (!system || system == wrapper || !GetProcAddress(system, symbol))
		return 2;
	if (LoadLibraryExA(name, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32) != system || LoadLibraryA(system_path) != system ||
		GetModuleHandleA(system_path) != system)
		return 3;
	if (LoadLibraryA(name) != wrapper || GetModuleHandleA(name) != wrapper)
		return 4;
	return 0;
}

int raven_entry(void)
{
	int result = check("local\\dxgi.dll", "dxgi.dll", "C:\\Windows\\System32\\dxgi.dll", "CreateDXGIFactory1", FALSE);
	if (result)
		return result;
	result = check("local\\d3d11.dll", "d3d11.dll", "C:\\Windows\\System32\\d3d11.dll", "D3D11CreateDevice", TRUE);
	return result ? result + 4 : 0;
}
