#ifndef _WASM_DUMP_H
#define _WASM_DUMP_H

#include "../common/wasm_exec_env.h"
#include "../interpreter/wasm_interp.h"
#include <time.h>

extern struct timespec startAtNop;
extern struct timespec endAtNop;

void wasm_set_checkpoint(bool f);
bool wasm_get_checkpoint();
bool wasm_ckpt_profile_enabled(void);
void wasm_ckpt_profile_reset_events(void);
void wasm_ckpt_profile_record_phase(const char *phase,
                                    const struct timespec *start_ts,
                                    const struct timespec *end_ts);
void wasm_ckpt_profile_finish_checkpoint(void);
void wasm_ckpt_profile_finish_restore(const struct timespec *start_ts,
                                      const struct timespec *end_ts);

int wasm_dump(WASMExecEnv *exec_env,
         WASMModuleInstance *module,
         WASMMemoryInstance *memory,
         WASMGlobalInstance *globals,
         uint8 *global_data,
         uint8 *global_addr,
         WASMFunctionInstance *cur_func,
         struct WASMInterpFrame *frame,
         register uint8 *frame_ip,
         register uint32 *frame_sp,
         WASMBranchBlock *frame_csp,
        //  uint32 *frame_tsp,
         uint8 *frame_ip_end,
         uint8 *else_addr,
         uint8 *end_addr,
         uint8 *maddr,
         bool done_flag);


#endif // _WASM_CHECKPOINT_H
