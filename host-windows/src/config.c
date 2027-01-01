/* config.ini, next to other programs' settings in %APPDATA%\PS2-EmotionStream. */
#include "host.h"

#include <shlobj.h>
#include <stdio.h>

static WCHAR s_path[MAX_PATH];

static const char INITIAL[] =
	"; PS2-EmotionStream settings. Save the file and reconnect the PS2 to apply changes.\r\n"
	"\r\n"
	"[apps]\r\n"
	"; Games and programs for the PS2's list: name=path, command or link\r\n"
	"; Example: My Game=C:\\Games\\MyGame\\game.exe\r\n";

void config_init(const WCHAR *path)
{
	WCHAR dir[MAX_PATH];
	HANDLE f;
	DWORD n;
	HKEY key;

	if (path) {
		GetFullPathNameW(path, MAX_PATH, s_path, NULL);
	} else {
		SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, dir);
		wcscat_s(dir, MAX_PATH, L"\\PS2-EmotionStream");
		CreateDirectoryW(dir, NULL);
		swprintf(s_path, MAX_PATH, L"%ls\\config.ini", dir);
	}
	f = CreateFileW(s_path, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return; /* already there */
	WriteFile(f, INITIAL, sizeof(INITIAL) - 1, &n, NULL);
	if (!RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &key)) {
		static const char steam[] = "Steam=steam://open/bigpicture\r\n";
		WriteFile(f, steam, sizeof(steam) - 1, &n, NULL);
		RegCloseKey(key);
	}
	CloseHandle(f);
}

const WCHAR *config_path(void)
{
	return s_path;
}

/* The PS2 only has an ASCII font. */
static void ascii(char *out, int size, const WCHAR *in)
{
	int i;

	for (i = 0; i < size - 1 && in[i]; i++)
		out[i] = in[i] >= 32 && in[i] < 127 ? (char)in[i] : '?';
	memset(out + i, 0, size - i);
}

int config_apps(struct app *apps, int max)
{
	static WCHAR names[16384]; /* only used by the network thread */
	const WCHAR *p;
	int n = 1;

	memset(apps, 0, max * sizeof(*apps));
	strcpy(apps[0].name, "Desktop");
	GetPrivateProfileStringW(L"apps", NULL, L"", names, 16384, s_path);
	for (p = names; *p && n < max; p += wcslen(p) + 1) {
		GetPrivateProfileStringW(L"apps", p, L"", apps[n].command, 512, s_path);
		if (!apps[n].command[0])
			continue;
		ascii(apps[n].name, sizeof(apps[n].name), p);
		n++;
	}
	return n;
}

static void hex(WCHAR *out, const uint8_t *in, int n)
{
	int i;

	for (i = 0; i < n; i++)
		swprintf(out + i * 2, 3, L"%02x", in[i]);
}

int config_key(const uint8_t id[8], uint8_t key[16])
{
	WCHAR name[17], value[128];
	int i;

	hex(name, id, 8);
	GetPrivateProfileStringW(L"paired", name, L"", value, 128, s_path);
	for (i = 0; i < 16; i++) {
		unsigned byte;
		if (!value[i * 2] || swscanf(value + i * 2, L"%2x", &byte) != 1)
			return 0;
		key[i] = (uint8_t)byte;
	}
	return 1;
}

void config_pair(const uint8_t id[8], const uint8_t key[16], const char *name)
{
	WCHAR entry[17], value[128];

	hex(entry, id, 8);
	hex(value, key, 16);
	swprintf(value + 32, 96, L" %hs", name);
	if (!WritePrivateProfileStringW(L"paired", entry, value, s_path))
		log_line("Cannot write %ls, the PS2 will have to pair again", s_path);
}

int config_int(const WCHAR *name, int fallback)
{
	return GetPrivateProfileIntW(L"settings", name, fallback, s_path);
}

void config_set_int(const WCHAR *name, int value)
{
	WCHAR text[16];

	swprintf(text, 16, L"%d", value);
	WritePrivateProfileStringW(L"settings", name, text, s_path);
}
