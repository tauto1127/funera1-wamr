#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>
#include <stdint.h>

#include "../interpreter/wasm_runtime.h"
#include "wasm_migration.h"
#include "wasm_dump.h"
#include "wasm_dispatch.h"

struct timespec startAtNop;  // 定義（初期化しない）
struct timespec endAtNop;    // 定義（初期化しない）

#define BH_PLATFORM_LINUX 0
#if WASM_ENABLE_FAST_INTERP == 0

static char *image_dir = ".";
void set_image_dir(char* dir)
{
    image_dir = dir;
}
char* get_image_dir()
{
    return image_dir;
}

FILE* open_image(const char* file, const char* flag) {
    char path[1024];  // image_dir + "/" + file 用バッファ
    char* image_dir = get_image_dir();

    // image_dir の末尾が '/' かどうかを確認
    size_t len = strlen(image_dir);
    if (len > 0 && image_dir[len - 1] == '/') {
        // スラッシュあり → そのまま結合
        snprintf(path, sizeof(path), "%s%s", image_dir, file);
    } else {
        // スラッシュなし → '/' を補って結合
        snprintf(path, sizeof(path), "%s/%s", image_dir, file);
    }
    snprintf(path, sizeof(path), "%s/%s", image_dir, file);  // パスを構築

    FILE *fp = fopen(path, flag);
    if (fp == NULL) {
        fprintf(stderr, "failed to open %s\n", file);
        return NULL;
    }
    return fp;
}

bool
wasm_ckpt_profile_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        const char *env = getenv("NOP_CKPT");
        enabled = (env && strcmp(env, "1") == 0) ? 1 : 0;
    }

    return enabled == 1;
}

static uint64_t
ckpt_timespec_to_ns(const struct timespec *ts)
{
    return (uint64_t)ts->tv_sec * (uint64_t)1000000000ULL
           + (uint64_t)ts->tv_nsec;
}

static uint64_t
ckpt_now_ns(clockid_t clk_id)
{
    struct timespec ts;

    if (clock_gettime(clk_id, &ts) != 0) {
        return 0;
    }

    return ckpt_timespec_to_ns(&ts);
}

static bool
build_profile_csv_name(char *out, size_t out_sz, const char *prefix)
{
    struct timespec ts;
    struct tm tm_info;
    time_t wall_time;
    char stamp[15] = { 0 };
    int len;
    const char *name_prefix = prefix ? prefix : "ckpt_events";

    if (!out || out_sz == 0) {
        return false;
    }

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        goto fallback;
    }

    wall_time = (time_t)ts.tv_sec;
    if (!localtime_r(&wall_time, &tm_info)) {
        goto fallback;
    }

    if (strftime(stamp, sizeof(stamp), "%Y%m%d%H%M%S", &tm_info) == 0) {
        goto fallback;
    }

    len = snprintf(out, out_sz, "%s_%s.csv", name_prefix, stamp);
    return len > 0 && (size_t)len < out_sz;

fallback:
    len = snprintf(out, out_sz, "%s_19700101000000.csv", name_prefix);
    return len > 0 && (size_t)len < out_sz;
}

typedef struct CkptProfileEvent {
    int thread_id;
    char phase[32];
    uint64_t start_ns;
    uint64_t end_ns;
} CkptProfileEvent;

static CkptProfileEvent *g_ckpt_profile_events = NULL;
static uint32 g_ckpt_profile_event_count = 0;
static uint32 g_ckpt_profile_event_capacity = 0;

static void
ckpt_profile_reset_events_internal(void)
{
    g_ckpt_profile_event_count = 0;
}

static void
ckpt_emit_csv(int thread_id, const char *phase, uint64_t start_ns, uint64_t end_ns)
{
    CkptProfileEvent *new_events;
    CkptProfileEvent *event;
    uint32 new_capacity;

    if (!wasm_ckpt_profile_enabled() || !phase) {
        return;
    }

    if (end_ns < start_ns) {
        end_ns = start_ns;
    }

    if (g_ckpt_profile_event_count == g_ckpt_profile_event_capacity) {
        new_capacity = g_ckpt_profile_event_capacity > 0
                           ? g_ckpt_profile_event_capacity * 2
                           : 32;
        new_events = realloc(g_ckpt_profile_events,
                             sizeof(CkptProfileEvent) * new_capacity);
        if (!new_events) {
            return;
        }
        g_ckpt_profile_events = new_events;
        g_ckpt_profile_event_capacity = new_capacity;
    }

    event = &g_ckpt_profile_events[g_ckpt_profile_event_count++];
    event->thread_id = thread_id;
    event->start_ns = start_ns;
    event->end_ns = end_ns;
    snprintf(event->phase, sizeof(event->phase), "%s", phase);
}

static void
ckpt_flush_csv(const char *prefix)
{
    char file_name[64];
    FILE *fp;
    long file_pos;
    uint32 i;

    if (!wasm_ckpt_profile_enabled()) {
        return;
    }

    if (!build_profile_csv_name(file_name, sizeof(file_name), prefix)) {
        return;
    }

    fp = open_image(file_name, "a+");
    if (!fp) {
        return;
    }

    if (fseek(fp, 0, SEEK_END) == 0) {
        file_pos = ftell(fp);
        if (file_pos == 0) {
            fprintf(fp, "thread_id,phase,start_ns,end_ns,duration_ns\n");
        }
    }

    for (i = 0; i < g_ckpt_profile_event_count; i++) {
        uint64_t duration_ns = 0;
        CkptProfileEvent *event = &g_ckpt_profile_events[i];

        if (event->end_ns >= event->start_ns) {
            duration_ns = event->end_ns - event->start_ns;
        }
        fprintf(fp, "%d,%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
                event->thread_id, event->phase, event->start_ns, event->end_ns,
                duration_ns);
    }
    g_ckpt_profile_event_count = 0;
    fclose(fp);
}

void
wasm_ckpt_profile_finish_checkpoint(void)
{
    if (!wasm_ckpt_profile_enabled()) {
        return;
    }

    ckpt_emit_csv(-2, "ckpt_total", ckpt_timespec_to_ns(&startAtNop),
                  ckpt_timespec_to_ns(&endAtNop));
    ckpt_flush_csv("ckpt_events");
}

void
wasm_ckpt_profile_reset_events(void)
{
    if (!wasm_ckpt_profile_enabled()) {
        return;
    }

    ckpt_profile_reset_events_internal();
}

void
wasm_ckpt_profile_record_phase(const char *phase,
                               const struct timespec *start_ts,
                               const struct timespec *end_ts)
{
    if (!wasm_ckpt_profile_enabled() || !phase || !start_ts || !end_ts) {
        return;
    }

    ckpt_emit_csv(-2, phase, ckpt_timespec_to_ns(start_ts),
                  ckpt_timespec_to_ns(end_ts));
}

void
wasm_ckpt_profile_finish_restore(const struct timespec *start_ts,
                                 const struct timespec *end_ts)
{
    if (!wasm_ckpt_profile_enabled() || !start_ts || !end_ts) {
        return;
    }

    ckpt_emit_csv(-2, "restore_total", ckpt_timespec_to_ns(start_ts),
                  ckpt_timespec_to_ns(end_ts));
    ckpt_flush_csv("restore_events");
}

static bool
ckpt_log_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        const char *env = getenv("NOP_CKPT_LOG");
        enabled = (env && strcmp(env, "1") == 0) ? 1 : 0;
    }

    return enabled == 1;
}

static uint32
ckpt_count_frame_depth(struct WASMInterpFrame *frame)
{
    uint32 depth = 0;
    while (frame && frame->function) {
        depth++;
        frame = frame->prev_frame;
    }
    return depth;
}

static void
ckpt_log_frame_summary(WASMExecEnv *exec_env, struct WASMInterpFrame *frame)
{
    WASMModuleInstance *module;
    uint32 depth;
    int i = 0;
    struct WASMInterpFrame *it = frame;

    if (!ckpt_log_enabled() || !frame) {
        return;
    }

    module = (WASMModuleInstance *)exec_env->module_inst;
    depth = ckpt_count_frame_depth(frame);

    fprintf(stderr, "[ckpt-log] frame_depth=%u\n", depth);
    while (it && it->function) {
        uint32 fidx = (uint32)(it->function - module->e->functions);
        fprintf(stderr, "[ckpt-log] frame[%d]_fidx=%u\n", i, fidx);
        it = it->prev_frame;
        i++;
    }
}



// #define skip_leb(p) while (*p++ & 0x80)
#define skip_leb(p)                     \
    while (1) {                         \
        if (*p & 0x80)p++;              \
        else break;                     \
    }                                   \

int64_t get_time(struct timespec ts1, struct timespec ts2) {
  int64_t sec = ts2.tv_sec - ts1.tv_sec;
  int64_t nsec = ts2.tv_nsec - ts1.tv_nsec;
  // std::cerr << sec << ", " << nsec << std::endl;
  return sec * 1e9 + nsec;
}

/* common_functions */
int dump_value(void *ptr, size_t size, size_t nmemb, FILE *stream) {
    if (stream == NULL) {
        return -1;
    }
    return fwrite(ptr, size, nmemb, stream);
}

int debug_memories(WASMModuleInstance *module) {
    printf("=== debug memories ===\n");
    printf("memory_count: %d\n", module->memory_count);
    
    // bytes_per_page
    for (int i = 0; i < module->memory_count; i++) {
        WASMMemoryInstance *memory = (WASMMemoryInstance *)(module->memories[i]);
        printf("%d) bytes_per_page: %d\n", i, memory->num_bytes_per_page);
        printf("%d) cur_page_count: %d\n", i, memory->cur_page_count);
        printf("%d) max_page_count: %d\n", i, memory->max_page_count);
        printf("\n");
    }

    printf("=== debug memories ===\n");
    return 0;
}

// 積まれてるframe stackを出力する
void debug_frame_info(WASMExecEnv* exec_env, WASMInterpFrame *frame) {
    WASMModuleInstance *module = exec_env->module_inst;

    int cnt = 0;
    printf("=== DEBUG Frame Stack ===\n");
    do {
        cnt++;
        if (frame->function == NULL) {
            printf("%d) func_idx: -1\n", cnt);
        }
        else {
            printf("%d) func_idx: %ld\n", cnt, frame->function - module->e->functions);
        }
    } while ((frame = frame->prev_frame));
    printf("=== DEBUG Frame Stack ===\n");
}

// func_instの先頭からlimitまでのopcodeを出力する
int debug_function_opcodes(WASMModuleInstance *module, WASMFunctionInstance* func, uint32 limit) {
    FILE *fp = fopen("wamr_opcode.log", "a");
    if (fp == NULL) return -1;

    fprintf(fp, "fidx: %ld\n", func - module->e->functions);
    uint8 *ip = wasm_get_func_code(func);
    uint8 *ip_end = wasm_get_func_code_end(func);
    
    for (int i = 0; i < (int)limit; i++) {
        fprintf(fp, "%d) opcode: 0x%x\n", i+1, *ip);
        ip = dispatch(ip, ip_end);
        if (ip >= ip_end) break;
    }

    fclose(fp);
    return 0;
}

// int debug_flag = 0;
// ipからip_limまでにopcodeがいくつかるかを返す
int get_opcode_offset(uint8 *ip, uint8 *ip_lim) {
    uint32 cnt = 0;
    bh_assert(ip != NULL);
    bh_assert(ip_lim != NULL);
    bh_assert(ip <= ip_lim);
    if (ip > ip_lim) return -1;
    if (ip == ip_lim) return 0;
    while (1) {
        // LOG_DEBUG("get_opcode_offset::ip: 0x%x\n", *ip);
        // if (debug_flag) {
        //     printf("(cnt, opcode) = (%d, 0x%x)\n", cnt, *ip);
        // }
        ip = dispatch(ip, ip_lim);
        cnt++;
        if (ip >= ip_lim) break;
    }
    return cnt;
}

// TODO: コードごちゃごちゃで読めないので、整理する
uint8* get_type_stack(uint32 fidx, uint32 offset, uint32* type_stack_size,
                      bool is_return_address, int thread_id) {
    uint64_t phase_start_ns = 0;
    uint64_t phase_end_ns = 0;
    bool profile_enabled = wasm_ckpt_profile_enabled();

    if (profile_enabled) {
        phase_start_ns = ckpt_now_ns(CLOCK_MONOTONIC);
    }

    FILE *tablemap_func = open_image("tablemap_func", "rb");
    if (!tablemap_func) printf("not found tablemap_func\n");
    FILE *tablemap_offset = open_image("tablemap_offset", "rb");
    if (!tablemap_func) printf("not found tablemap_offset\n");
    FILE *type_table = open_image("type_table", "rb");
    if (!tablemap_func) printf("not found type_table\n");
    
    /// tablemap_func
    fseek(tablemap_func, fidx*sizeof(uint32)*3, SEEK_SET);
    uint32 ffidx;
    uint64 tablemap_offset_addr;
    fread(&ffidx, sizeof(uint32), 1, tablemap_func);
    if (fidx != ffidx) {
        perror("tablemap_funcがおかしい\n");
        exit(1);
    }
    fread(&tablemap_offset_addr, sizeof(uint64), 1, tablemap_func);

    /// tablemap_offset
    fseek(tablemap_offset, tablemap_offset_addr, SEEK_SET);
    // 関数fidxのローカルを取得
    uint32 locals_size;
    fread(&locals_size, sizeof(uint32), 1, tablemap_offset);
    uint8 locals[locals_size];
    fread(locals, sizeof(uint8), locals_size, tablemap_offset);
    // 対応するoffsetまで移動
    uint32 ooffset;
    uint64 type_table_addr, pre_type_table_addr;
    while(!feof(tablemap_offset)) {
       fread(&ooffset, sizeof(uint32), 1, tablemap_offset); 
       fread(&type_table_addr, sizeof(uint64), 1, tablemap_offset); 
       if (offset == ooffset) break;
       pre_type_table_addr = type_table_addr;
    }
    if (feof(tablemap_offset)) {
        perror("tablemap_offsetがおかしい\n");
        exit(1);
    }
    // type_table_addr = pre_type_table_addr;

    /// type_table
    fseek(type_table, type_table_addr, SEEK_SET);
    uint32 stack_size;
    fread(&stack_size, sizeof(uint32), 1, type_table);
    uint8 stack[stack_size];
    fread(stack, sizeof(uint8), stack_size, type_table);

    if (is_return_address) {
        fread(&stack_size, sizeof(uint32), 1, type_table);
        fread(stack, sizeof(uint8), stack_size, type_table);
    }

    // uint8 type_stack[locals_size + stack_size];
    uint8* type_stack = malloc(locals_size + stack_size);
    for (uint32 i = 0; i < locals_size; ++i) type_stack[i] = locals[i];
    for (uint32 i = 0; i < stack_size; ++i) type_stack[locals_size + i] = stack[i];

    fclose(tablemap_func);
    fclose(tablemap_offset);
    fclose(type_table);

    if (profile_enabled) {
        phase_end_ns = ckpt_now_ns(CLOCK_MONOTONIC);
        ckpt_emit_csv(thread_id, "dump_stack_type_stack", phase_start_ns,
                      phase_end_ns);
    }

    *type_stack_size = locals_size + stack_size;
    return type_stack;
}

/* wasm_dump */
static void
_dump_stack(WASMExecEnv *exec_env, struct WASMInterpFrame *frame, FILE *fp,
            bool is_top, int thread_id)
{
    int i;
    WASMModuleInstance *module = exec_env->module_inst;
    uint64_t phase_start_ns = 0;
    uint64_t phase_end_ns = 0;
    bool profile_enabled = wasm_ckpt_profile_enabled();

    if (profile_enabled) {
        phase_start_ns = ckpt_now_ns(CLOCK_MONOTONIC);
    }

    // Entry function
    // wasm_dump_stackの方でdump

    // リターンアドレス
    // NOTE: 1番下のframeのときだけ、prev_frameではなくframeのリターンアドレスを出力する
    WASMInterpFrame* prev_frame = (frame->prev_frame->function ? frame->prev_frame : frame);
    uint32 fidx = prev_frame->function - module->e->functions;
    uint32 offset = prev_frame->ip - wasm_get_func_code(prev_frame->function);
    fwrite(&fidx, sizeof(uint32), 1, fp);
    fwrite(&offset, sizeof(uint32), 1, fp);

    // 型スタックのサイズ
    WASMFunctionInstance *func = frame->function;
    uint32 locals = func->param_count + func->local_count;
    // uint32 type_stack_size = (frame->tsp - frame->tsp_bottom);
    // uint32 full_type_stack_size = type_stack_size + locals;
    // fwrite(&full_type_stack_size, sizeof(uint32), 1, fp);

    // 型スタックの中身
    uint32 type_stack_size_from_file;
    uint32 fidx_now = frame->function - module->e->functions;
    uint32 offset_now = frame->ip - wasm_get_func_code(frame->function);
    // printf("[DEBUG]now addr: (%d, %d)\n", fidx_now, offset_now);
    uint8* type_stack_from_file = get_type_stack(
        fidx_now, offset_now, &type_stack_size_from_file, !is_top, thread_id);
    fwrite(&type_stack_size_from_file, sizeof(uint32), 1, fp);
    fwrite(type_stack_from_file, sizeof(uint8), type_stack_size_from_file, fp);
    free(type_stack_from_file);

    // 値スタックの中身
    uint32 local_cell_num = func->param_cell_num + func->local_cell_num;
    uint32 value_stack_size = frame->sp - frame->sp_bottom;
    fwrite(frame->lp, sizeof(uint32), local_cell_num, fp);
    fwrite(frame->sp_bottom, sizeof(uint32), value_stack_size, fp);

    // ラベルスタックのサイズ
    uint32 ctrl_stack_size = frame->csp - frame->csp_bottom;
    fwrite(&ctrl_stack_size, sizeof(uint32), 1, fp);

    // ラベルスタックの中身
    WASMBranchBlock *csp = frame->csp_bottom;
    uint32 addr;
    uint8* ip_start = wasm_get_func_code(frame->function);
    for (i = 0; i < ctrl_stack_size; ++i, ++csp) {
        // uint8 *begin_addr;
        addr = get_addr_offset(csp->begin_addr, ip_start);
        fwrite(&addr, sizeof(uint32), 1, fp);

        // uint8 *target_addr;
        addr = get_addr_offset(csp->target_addr, ip_start);
        fwrite(&addr, sizeof(uint32), 1, fp);

        // uint32 *frame_sp;
        addr = get_addr_offset(csp->frame_sp, frame->sp_bottom);
        fwrite(&addr, sizeof(uint32), 1, fp);

        // uint32 *frame_tsp;
        // addr = get_addr_offset(csp->frame_tsp, frame->tsp_bottom);
        // fwrite(&addr, sizeof(uint32), 1, fp);
        
        // uint32 cell_num;
        fwrite(&csp->cell_num, sizeof(uint32), 1, fp);

        // uint32 count;
        // fwrite(&csp->count, sizeof(uint32), 1, fp);
    }

    if (profile_enabled) {
        phase_end_ns = ckpt_now_ns(CLOCK_MONOTONIC);
        ckpt_emit_csv(thread_id, "dump_stack_frame_data", phase_start_ns,
                      phase_end_ns);
    }
}


int
wasm_dump_stack(WASMExecEnv *exec_env, struct WASMInterpFrame *frame)
{
    WASMModuleInstance *module =
        (WASMModuleInstance *)exec_env->module_inst;
    bool profile_enabled = wasm_ckpt_profile_enabled();
    bool log_enabled = ckpt_log_enabled();
    uint64_t frames_start_ns = 0;
    uint64_t frames_end_ns = 0;
    uint64_t frame_count_start_ns = 0;
    uint64_t frame_count_end_ns = 0;
    int thread_id = -1;

    if (profile_enabled) {
        frames_start_ns = ckpt_now_ns(CLOCK_MONOTONIC);
    }

    // frameをtopからbottomまで走査する
    char file[32];
    int i = 0;
    if (log_enabled) {
        fprintf(stderr, "[ckpt-log] dump_stack begin\n");
    }
    do {
        // dummy framenならbreak
        if (frame->function == NULL) {
            if (log_enabled) {
                fprintf(stderr,
                        "[ckpt-log] dump_stack stop reason=dummy_frame "
                        "written_frames=%d\n",
                        i);
            }
            break;
        }

        ++i;
        sprintf(file, "stack%d.img", i);
        FILE *fp = open_image(file, "wb");

        uint32 entry_fidx = frame->function - module->e->functions;
        if (log_enabled) {
            uint32 ip_offset = frame->ip - wasm_get_func_code(frame->function);
            fprintf(stderr,
                    "[ckpt-log] dump_stack frame index=%d file=%s fidx=%u "
                    "ip_off=%u value_cells=%u ctrl_cells=%u\n",
                    i, file, entry_fidx, ip_offset,
                    (unsigned)(frame->sp - frame->sp_bottom),
                    (unsigned)(frame->csp - frame->csp_bottom));
        }
        fwrite(&entry_fidx, sizeof(uint32), 1, fp);

        _dump_stack(exec_env, frame, fp, (i == 1), thread_id);
        fclose(fp);
    } while((frame = frame->prev_frame));

    if (log_enabled) {
        fprintf(stderr, "[ckpt-log] dump_stack end total_frames=%d\n", i);
    }

    if (profile_enabled) {
        frames_end_ns = ckpt_now_ns(CLOCK_MONOTONIC);
        ckpt_emit_csv(thread_id, "dump_stack_frames", frames_start_ns,
                      frames_end_ns);
        frame_count_start_ns = ckpt_now_ns(CLOCK_MONOTONIC);
    }

    // frame stackのサイズを保存
    FILE *fp = open_image("frame.img", "wb");
    fwrite(&i, sizeof(uint32), 1, fp);
    fclose(fp);

    if (profile_enabled) {
        frame_count_end_ns = ckpt_now_ns(CLOCK_MONOTONIC);
        ckpt_emit_csv(thread_id, "dump_stack_frame_count",
                      frame_count_start_ns, frame_count_end_ns);
    }

    return 0;
}

int is_dirty(uint64 pagemap_entry) {
    return (pagemap_entry>>62&1) | (pagemap_entry>>63&1);
}

int is_soft_dirty(uint64 pagemap_entry) {
    return (pagemap_entry >> 55 & 1);
}

// 副作用あり
int get_pagemap(unsigned long memory_addr) {
    const int PAGE_SIZE = 4096;
    int fd;
    // プロセスのpagemapを開く
    fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd == -1) {
        perror("Error opening pagemap");
        return -1;
    }

    // pfnに対応するpagemapエントリを取得
    unsigned long pfn = memory_addr / PAGE_SIZE;
    off_t offset = sizeof(uint64) * pfn;
    if (lseek(fd, offset, SEEK_SET) == -1) {
        perror("Error seeking to pagemap entry");
        close(fd);
        return -1;
    }
    return fd;
}

// dirty pageの場合1を返す. not dirtyならば0. ただし、Linux以外は必ず1を返す
int check_soft_dirty(int fd, uint8* addr) {
#if BH_PLATFORM_LINUX == 1
    const int PAGEMAP_LENGTH = 8;
    const int PAGE_SIZE = 4096;
    uint64 pagemap_entry;
    unsigned long pfn = (unsigned long)addr / PAGE_SIZE;
    off_t offset = sizeof(uint64) * pfn;
    if (lseek(fd, offset, SEEK_SET) == -1) {
        perror("Error seeking to pagemap entry");
        close(fd);
        return -1;
    }

    if (read(fd, &pagemap_entry, PAGEMAP_LENGTH) != PAGEMAP_LENGTH) {
        perror("Error reading pagemap entry");
        close(fd);
        return -1;
    }

    // dirty pageのみdump
    // if (is_dirty(pagemap_entry)) {
    return is_soft_dirty(pagemap_entry);
#else
    // linux以外は確定で1を返す
    return 1;
#endif
}

int dump_dirty_memory(WASMMemoryInstance *memory) {
    const int PAGE_SIZE = 4096;
    FILE *memory_fp = open_image("memory.img", "wb");
    uint64 pagemap_entry;

#if BH_PLATFORM_LINUX == 1
    int fd = get_pagemap(memory->memory_data);
#else
    // check_soft_dirtyでfdを使っているのでダミー用. 
    // もっといい実装がありそう
    int fd = 0;
#endif

    uint8* memory_data = memory->memory_data;
    uint8* memory_data_end = memory->memory_data_end;
    int i = 0;
    for (uint8* addr = memory->memory_data; addr < memory_data_end; addr += PAGE_SIZE, ++i) {
        if (check_soft_dirty(fd, addr)) {
            uint32 offset = (uint64)addr - (uint64)memory_data;
            fwrite(&offset, sizeof(uint32), 1, memory_fp);
            fwrite(addr, PAGE_SIZE, 1, memory_fp);
        }
    }

#if BH_PLATFORM_LINUX == 1
    close(fd);
#endif
    fclose(memory_fp);
    return 0;
}

int wasm_dump_memory(WASMMemoryInstance *memory) {
    FILE *mem_size_fp = open_image("mem_page_count.img", "wb");

    dump_dirty_memory(memory);


    printf("page_count: %d\n", memory->cur_page_count);
    fwrite(&(memory->cur_page_count), sizeof(uint32), 1, mem_size_fp);

    fclose(mem_size_fp);

    // デバッグのために、すべてのメモリも保存
    // FILE *all_memory_fp = open_image("all_memory.img", "wb");
    // fwrite(memory->memory_data, sizeof(uint8),
    //        memory->num_bytes_per_page * memory->cur_page_count, all_memory_fp);
    // fclose(all_memory_fp);
    return 0;
}

int wasm_dump_global(WASMModuleInstance *module, WASMGlobalInstance *globals, uint8* global_data) {
    FILE *fp;
    const char *file = "global.img";
    fp = open_image(file, "wb");
    if (fp == NULL) {
        fprintf(stderr, "failed to open %s\n", file);
        return -1;
    }

    // WASMMemoryInstance *memory = module->default_memory;
    uint8 *global_addr;
    for (int i = 0; i < module->e->global_count; i++) {
        switch (globals[i].type) {
            case VALUE_TYPE_I32:
            case VALUE_TYPE_F32:
                global_addr = get_global_addr_for_migration(global_data, (globals+i));
                fwrite(global_addr, sizeof(uint32), 1, fp);
                break;
            case VALUE_TYPE_I64:
            case VALUE_TYPE_F64:
                global_addr = get_global_addr_for_migration(global_data, (globals+i));
                fwrite(global_addr, sizeof(uint64), 1, fp);
                break;
            default:
                printf("type error:B\n");
                break;
        }
    }

    fclose(fp);
    return 0;
}

int wasm_dump_program_counter(
    WASMModuleInstance *module,
    WASMFunctionInstance *func,
    uint8 *frame_ip
)
{
    FILE *fp;
    const char *file = "program_counter.img";
    fp = open_image(file, "wb");
    if (fp == NULL) {
        fprintf(stderr, "failed to open %s\n", file);
        return -1;
    }

    uint32 fidx, p_offset;
    fidx = func - module->e->functions;
    p_offset = frame_ip - wasm_get_func_code(func);

    dump_value(&fidx, sizeof(uint32), 1, fp);
    dump_value(&p_offset, sizeof(uint32), 1, fp);

    return 0;
}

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
         bool done_flag)
{
    int rc;
    struct timespec ts1, ts2;
    bool profile_enabled = wasm_ckpt_profile_enabled();
    int thread_id = -1;
    uint64_t dump_start_ns = 0;
    uint64_t dump_end_ns = 0;

    if (profile_enabled) {
        ckpt_profile_reset_events_internal();
        dump_start_ns = ckpt_now_ns(CLOCK_MONOTONIC);
        ckpt_emit_csv(-2, "ckpt_trigger", ckpt_timespec_to_ns(&startAtNop),
                      dump_start_ns);
    }
    ckpt_log_frame_summary(exec_env, frame);

    // dump linear memory
    clock_gettime(CLOCK_MONOTONIC, &ts1);
    rc = wasm_dump_memory(memory);
    clock_gettime(CLOCK_MONOTONIC, &ts2);
    if (profile_enabled) {
        ckpt_emit_csv(thread_id, "dump_memory", ckpt_timespec_to_ns(&ts1),
                      ckpt_timespec_to_ns(&ts2));
    }
    else {
        fprintf(stderr, "memory, %lu\n", get_time(ts1, ts2));
    }
    if (rc < 0) {
        LOG_ERROR("Failed to dump linear memory\n");
        return rc;
    }

    // dump globals
    clock_gettime(CLOCK_MONOTONIC, &ts1);
    rc = wasm_dump_global(module, globals, global_data);
    clock_gettime(CLOCK_MONOTONIC, &ts2);
    if (profile_enabled) {
        ckpt_emit_csv(thread_id, "dump_global", ckpt_timespec_to_ns(&ts1),
                      ckpt_timespec_to_ns(&ts2));
    }
    else {
        fprintf(stderr, "global, %lu\n", get_time(ts1, ts2));
    }
    if (rc < 0) {
        LOG_ERROR("Failed to dump globals\n");
        return rc;
    }

    // dump program counter
    clock_gettime(CLOCK_MONOTONIC, &ts1);
    rc = wasm_dump_program_counter(module, cur_func, frame_ip);
    clock_gettime(CLOCK_MONOTONIC, &ts2);
    if (profile_enabled) {
        ckpt_emit_csv(thread_id, "dump_pc", ckpt_timespec_to_ns(&ts1),
                      ckpt_timespec_to_ns(&ts2));
    }
    else {
        fprintf(stderr, "program counter, %lu\n", get_time(ts1, ts2));
    }
    if (rc < 0) {
        LOG_ERROR("Failed to dump program_counter\n");
        return rc;
    }

    // dump stack
    clock_gettime(CLOCK_MONOTONIC, &ts1);
    rc = wasm_dump_stack(exec_env, frame);
    clock_gettime(CLOCK_MONOTONIC, &ts2);
    if (profile_enabled) {
        ckpt_emit_csv(thread_id, "dump_stack", ckpt_timespec_to_ns(&ts1),
                      ckpt_timespec_to_ns(&ts2));
    }
    else {
        fprintf(stderr, "stack, %lu\n", get_time(ts1, ts2));
    }
    if (rc < 0) {
        LOG_ERROR("Failed to dump frame\n");
        return rc;
    }

    if (profile_enabled) {
        dump_end_ns = ckpt_now_ns(CLOCK_MONOTONIC);
        ckpt_emit_csv(thread_id, "dump_total", dump_start_ns, dump_end_ns);
    }

    LOG_VERBOSE("Success to dump img for wamr\n");
    return 0;
}

static bool sig_flag = false;

// void wasm_runtime_checkpoint() {
//     wasm_set_checkpoint(true);
// }

inline 
void wasm_set_checkpoint(bool f) {
    sig_flag = f;
}

inline 
bool wasm_get_checkpoint() {
    return sig_flag;
}
#endif // WASM_ENABLE_FAST_INTERP
