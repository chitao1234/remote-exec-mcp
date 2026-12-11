#include "rex/rex_platform.h"
#include "native_os2_internal.h"

static rex_bool own_module_path(char *path, rex_size capacity, rex_error *err)
{
    PTIB tib;
    PPIB pib;
    APIRET rc;

    rc = DosGetInfoBlocks(&tib, &pib);
    if (rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot query the daemon module");
        return REX_FALSE;
    }
    rc = DosQueryModuleName((HMODULE)pib->pib_hmte, (ULONG)capacity, path);
    if (rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot query the daemon executable path");
        return REX_FALSE;
    }
    return REX_TRUE;
}

const char *rex_platform_name(void)
{
    return "os2";
}

rex_result rex_platform_self_path(char *path, rex_size capacity, rex_error *err)
{
    if (path == NULL || capacity == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid self path buffer");
        return REX_ERR_INVALID;
    }
    if (!own_module_path(path, capacity, err))
        return (err != NULL && err->code != REX_OK) ? err->code : REX_ERR_IO;
    return REX_OK;
}
