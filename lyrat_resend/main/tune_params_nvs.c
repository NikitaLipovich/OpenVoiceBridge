// The store of the parameter registry on the board (plan u1-audio-fix goal 002, docs/PARAMS.md): NVS namespace "tune",
// one 4-byte blob (a float) per parameter, the key is the parameter's name.
#include "tune_params.h"
#include "tune_params_nvs.h"

#include "nvs.h"

#define TP_NVS_NS "tune"

static nvs_handle_t s_rw;       // open from the first save or erase until the commit

static bool nvs_load(const char *name, float *v)
{
    nvs_handle_t h;
    if (nvs_open(TP_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;   // no namespace yet: nothing saved
    float got;
    size_t len = sizeof(got);
    bool ok = nvs_get_blob(h, name, &got, &len) == ESP_OK && len == sizeof(got) && got == got;
    nvs_close(h);
    if (ok) *v = got;
    return ok;
}

static bool rw_open(void)
{
    return s_rw || nvs_open(TP_NVS_NS, NVS_READWRITE, &s_rw) == ESP_OK;
}

static bool nvs_save(const char *name, float v)
{
    return rw_open() && nvs_set_blob(s_rw, name, &v, sizeof(v)) == ESP_OK;
}

static bool nvs_erase(const char *name)
{
    if (!rw_open()) return false;
    esp_err_t err = nvs_erase_key(s_rw, name);
    return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
}

static bool nvs_commit_close(void)
{
    if (!s_rw) return true;
    bool ok = nvs_commit(s_rw) == ESP_OK;
    nvs_close(s_rw);
    s_rw = 0;
    return ok;
}

static const tp_store_t STORE = {nvs_load, nvs_save, nvs_erase, nvs_commit_close};

const tp_store_t *tune_params_nvs_store(void) { return &STORE; }
