/* Exercise the built x64 DLL without initializing NGX or loading a model. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "../../engine/vk/vk_dlss_api.h"

#ifndef _M_X64
#error This ABI probe must load the companion in an x64 process.
#endif

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "Failed: %s\n", #expr); return 1; } } while (0)

int wmain(int argc, wchar_t **argv)
{
	HMODULE dll;
	fte_ngx_get_api_t get;
	const struct fte_ngx_api *sr;
	const struct fte_ngx_nr_api *nr;
	uint32_t count = 0;
	VkExtensionProperties *out = NULL;

	CHECK(argc == 2);
	dll = LoadLibraryExW(argv[1], NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!dll)
	{
		fprintf(stderr, "Loading companion failed (Win32 %lu)\n", GetLastError());
		return 1;
	}
	get = (fte_ngx_get_api_t)(void *)GetProcAddress(dll, "FTE_NGX_GetAPI");
	CHECK(get && !get(3));
	sr = get(2);
	nr = (const struct fte_ngx_nr_api *)get(4);
	CHECK(sr && nr && sr == &nr->sr);
	CHECK(get(5) == sr && ((const struct fte_ngx_nr_choice_api *)get(5))->choose);
	CHECK(sr->paths && sr->extensions && sr->init && sr->size && sr->create &&
		sr->draw && sr->release && sr->shutdown && sr->error);
	CHECK(nr->extensions && nr->available && nr->create && nr->draw);

	/* The scratch directory deliberately contains neither vendor runtime. */
	CHECK(sr->paths("."));
	CHECK(!sr->extensions(NULL, NULL, &count, &out));
	CHECK(!strcmp(sr->error(), "Missing nvngx_dlss.dll"));
	CHECK(!nr->extensions(NULL, NULL, &count, &out));
	CHECK(!strcmp(sr->error(), "Missing nvngx_dlssnr.dll"));
	CHECK(!nr->available());
	sr->shutdown();
	CHECK(FreeLibrary(dll));
	puts("DLSS x64 companion: ABI 5 and 4, SR compatibility and missing-runtime checks passed");
	return 0;
}
