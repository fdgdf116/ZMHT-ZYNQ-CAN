#include "upgrade/upgrade_backend_internal.h"
#include "upgrade/upgrade_manager.h"
#include "upgrade/upgrade_store.h"
#include <assert.h>
#include <stdio.h>

typedef struct {unsigned scenario, erased, written, verified, attempt;} fixture;
static int erase(void *context) { fixture *f=context; ++f->erased; return f->scenario == 0 ? -1 : 0; }
static int write_image(void *context) { fixture *f=context; ++f->written; return f->scenario == 1 ? -1 : 0; }
static int verify(void *context)
{
    fixture *f=context; ++f->verified;
    return f->scenario == 4 || (f->scenario == 3 && f->attempt == 3) ? 0 : -1;
}
static int progress(void *context, uint32_t state, uint32_t done, uint32_t attempt, uint32_t error)
{
    (void)done; (void)error;
    fixture *f=context; f->attempt=attempt;
    return f->scenario == 5 && state == UPGRADE_WRITING ? -1 : 0;
}
int main(void)
{
    for (unsigned scenario=0; scenario<6; ++scenario) {
        fixture f={.scenario=scenario};
        upgrade_retry_ops ops={erase, write_image, verify, progress, &f};
        uint32_t attempt, error;
        int result=upgrade_retry_write(&ops, &attempt, &error);
        if (scenario < 3) {
            assert(result && attempt == 3 && error == 11+scenario);
            assert(f.erased == 3 && f.written == (scenario ? 3U : 0U));
            assert(f.verified == (scenario == 2 ? 3U : 0U));
        } else if (scenario < 5) {
            assert(!result && attempt == (scenario == 3 ? 3U : 1U));
            assert(f.erased == attempt && f.written == attempt && f.verified == attempt);
        } else assert(result && attempt == 1 && error == UPGRADE_ERROR_STORAGE && f.erased == 1 && !f.written);
    }
    puts("C retry: erase/write/readback failures, third/first success and record failure passed");
}
