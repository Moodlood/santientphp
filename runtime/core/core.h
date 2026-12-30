#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// Core Primitive Printing
// ============================================================================

void sph_println_i32(int32_t val);
void sph_println_i64(int64_t val);
void sph_println_f32(float val);
void sph_println_f64(double val);
void sph_println_bool(int32_t val);
void sph_println_string(const char* val);
void sph_println_str_slice(const char* ptr, int64_t len);

// ============================================================================
// Raw Memory Allocator & Memory Tracking
// ============================================================================

void* sph_alloc(int64_t size);
void* sph_alloc_aligned(int64_t size, int64_t align);
void* sph_slab_alloc_untracked(int64_t size);
void* sph_alloc_profiled(int64_t size, const char* site);
void sph_free(void* ptr);
void sph_ffi_free(void* ptr);
void sph_slab_trim_thread_cache(void);
void sph_runtime_shutdown_cleanup(void);
void sph_mem_enable_profiling(int32_t enable);
void sph_mem_dump_profile(void);

typedef struct sph_mem_stats_ex {
    int64_t total_allocs;
    int64_t total_frees;
    int64_t current_bytes;
    int64_t peak_bytes;
    uint64_t tier_hits[5];
    uint64_t large_hits;
    int64_t total_allocated_bytes;
    int64_t total_freed_bytes;
    int64_t aux_alloc_count;
    int64_t aux_free_count;
    int64_t aux_alloc_bytes;
} sph_mem_stats_ex;

void sph_get_mem_stats_ex(sph_mem_stats_ex* out);
void sph_prof_enable_func_profiling(int32_t enable, const char* trace_out_path);
void sph_prof_func_enter(const char* name);
void sph_prof_func_exit(const char* name);
int64_t sph_alloc_count(void);
int64_t sph_free_count(void);
int64_t sph_current_bytes(void);
int64_t sph_peak_bytes(void);
void sph_mem_reset_stats(void);
void sph_mem_dump_leaks(void);
int32_t sph_mem_validate_ptr(void* ptr);
void sph_set_memory_limit(int64_t max_bytes);
int64_t sph_get_memory_limit(void);
void sph_set_arena_default_capacity(int64_t initial_bytes);
int64_t sph_get_arena_default_capacity(void);
void sph_runtime_configure_limits(int64_t memory_limit_bytes, int64_t arena_initial_bytes);

// ============================================================================
// Thread/Fiber-Local Exception Execution Context
// ============================================================================

typedef struct sph_exception_state {
    void* top_frame;
    void* current_exception;
} sph_exception_state;

sph_exception_state* sph_current_exception_state(void);
void sph_swap_exception_state(sph_exception_state* target, sph_exception_state* saved);

// ============================================================================
// Reference Counted Smart Pointers (Rc<T>)
// ============================================================================

typedef struct {
    int64_t ref_count;
    int64_t weak_count;
} sph_rc_header;

void* sph_rc_alloc(int64_t size);
void sph_rc_retain(void* ptr);
void sph_rc_release(void* ptr);
int64_t sph_rc_count(void* ptr);
void* sph_rc_downgrade(void* ptr);
void* sph_rc_upgrade(void* ptr);
void sph_rc_weak_release(void* ptr);
int64_t sph_rc_weak_count(void* ptr);

// ============================================================================
// Atomic Reference Counted Smart Pointers (Arc<T>)
// ============================================================================

typedef struct {
    int64_t ref_count;
    int64_t weak_count;
} sph_arc_header;

void* sph_arc_alloc(int64_t size);
void sph_arc_retain(void* ptr);
void sph_arc_release(void* ptr);
int64_t sph_arc_count(void* ptr);
void* sph_arc_downgrade(void* ptr);
void* sph_arc_upgrade(void* ptr);
void sph_arc_weak_release(void* ptr);
int64_t sph_arc_weak_count(void* ptr);

// ============================================================================
// Arena Region Allocator
// ============================================================================

typedef struct sph_arena_chunk {
    struct sph_arena_chunk* next;
    int64_t capacity;
    int64_t offset;
    uint64_t _pad_align;
} sph_arena_chunk;

typedef struct {
    sph_arena_chunk* first;
    sph_arena_chunk* current;
    int64_t default_chunk_size;
} sph_arena;

void* sph_arena_create(int64_t default_chunk_size);
void* sph_arena_alloc(void* arena_ptr, int64_t size, int64_t align);
void sph_arena_reset(void* arena_ptr);
void sph_arena_destroy(void* arena_ptr);

// ============================================================================
// Native String Operations
// ============================================================================

int64_t sph_string_len(const char* s);
char* sph_string_concat(const char* a, const char* b);
char* sph_string_append(char* s, const char* suffix);
int32_t sph_string_eq(const char* a, const char* b);
char* sph_string_slice(const char* s, int64_t start, int64_t len);
int32_t sph_string_slice_eq(const char* a, int64_t alen, const char* b, int64_t blen);
char* sph_string_slice_concat(const char* a, int64_t alen, const char* b, int64_t blen);
char* sph_string_concat_n(int32_t count, const char** parts, const int64_t* lens);
char* sph_string_append_len(char* s, int64_t slen, const char* suffix, int64_t suffix_len);

// ============================================================================
// Owned String Buffer (StringBuf) & Stack Formatter Primitives (FmtBuf)
// ============================================================================

typedef struct {
    char* ptr;
    int64_t len;
    int64_t cap;
} sph_string_buf;

void sph_string_buf_init(sph_string_buf* buf);
void sph_string_buf_init_with_cap(sph_string_buf* buf, int64_t cap);
void sph_string_buf_from_str(sph_string_buf* buf, const char* s, int64_t len);
void sph_string_buf_push_str(sph_string_buf* buf, const char* s, int64_t len);
void sph_string_buf_push_byte(sph_string_buf* buf, uint8_t b);
void sph_string_buf_push_char(sph_string_buf* buf, int32_t c);
void sph_string_buf_push_i32(sph_string_buf* buf, int32_t v);
void sph_string_buf_push_i64(sph_string_buf* buf, int64_t v);
void sph_string_buf_push_f64(sph_string_buf* buf, double v);
void sph_string_buf_push_bool(sph_string_buf* buf, int32_t v);
void sph_string_buf_clear(sph_string_buf* buf);
void sph_string_buf_clone(sph_string_buf* out, const sph_string_buf* src);
void sph_string_buf_drop(sph_string_buf* buf);
const char* sph_string_buf_cstr(const sph_string_buf* buf);

int64_t sph_fmt_append_bytes(uint8_t* buf, int64_t cap, int64_t len, const char* src, int64_t src_len);
int64_t sph_fmt_append_cstr(uint8_t* buf, int64_t cap, int64_t len, const char* cstr);
int64_t sph_fmt_append_byte(uint8_t* buf, int64_t cap, int64_t len, uint8_t b);
int64_t sph_fmt_append_i32(uint8_t* buf, int64_t cap, int64_t len, int32_t v);
int64_t sph_fmt_append_i64(uint8_t* buf, int64_t cap, int64_t len, int64_t v);
int64_t sph_fmt_append_f64(uint8_t* buf, int64_t cap, int64_t len, double v);
int64_t sph_fmt_append_bool(uint8_t* buf, int64_t cap, int64_t len, int32_t v);

// ============================================================================
// Dynamic Vector Collection (Vec<T>)
// ============================================================================

typedef struct {
    void* data;
    int64_t len;
    int64_t cap;
    int64_t elem_size;
} sph_vec;

void* sph_vec_create(int64_t elem_size, int64_t initial_cap);
void sph_vec_push(void* vec_ptr, const void* elem_ptr);
void sph_vec_pop(void* vec_ptr, void* out_elem);
void* sph_vec_get(void* vec_ptr, int64_t index);
void sph_vec_set(void* vec_ptr, int64_t index, const void* elem_ptr);
int64_t sph_vec_len(void* vec_ptr);
int64_t sph_vec_cap(void* vec_ptr);
void sph_vec_destroy(void* vec_ptr);

// ============================================================================
// Standard I/O, Filesystem & OS Process APIs
// ============================================================================

typedef char* (*sph_file_read_http_fn)(const char* url);
void sph_register_http_get_hook(sph_file_read_http_fn hook);
void sph_runtime_set_allow_url_fopen(int32_t enable);
int32_t sph_runtime_get_allow_url_fopen(void);

char* sph_file_read(const char* path);
int32_t sph_file_write(const char* path, const char* content);
int32_t sph_file_append(const char* path, const char* content);
int32_t sph_file_exists(const char* path);
int32_t sph_file_delete(const char* path);
int32_t sph_path_is_within_root(const char* root, const char* target);
int32_t sph_path_resolve_within_root(const char* root, const char* target);
void sph_process_exit(int32_t code);
char* sph_env_get(const char* name);
int32_t sph_env_set(const char* name, const char* value);
int64_t sph_time_millis(void);
int64_t sph_time_micros(void);
int32_t sph_process_pid(void);
uint32_t sph_random_u32(void);
int32_t sph_crypto_random_bytes(void* out, int64_t len);
void sph_crypto_zero(void* ptr, int64_t len);
char* sph_crypto_sha256(const char* input);
char* sph_crypto_sha256_bytes(const void* data, int64_t len);
char* sph_crypto_hmac_sha256(const char* key, const char* message);
char* sph_crypto_hmac_sha256_bytes(const void* key, int64_t key_len, const void* message, int64_t message_len);
int32_t sph_crypto_hmac_sha256_verify(const char* key, const char* message, const char* expected_hex);
int32_t sph_crypto_timingsafe_eq(const char* a, const char* b);
int32_t sph_crypto_timingsafe_memeq(const void* a, int64_t a_len, const void* b, int64_t b_len);
int32_t sph_net_listen(int32_t port);
void sph_net_close(int32_t fd);
int32_t sph_server_accept(int32_t server_fd, int32_t timeout_ms);
char* sph_server_read_request(int32_t client_fd, int32_t timeout_ms);
int32_t sph_server_write_response(int32_t client_fd, int32_t status_code, const char* content_type, const char* body);
int32_t sph_server_write_response_ex(int32_t client_fd, int32_t status_code, const char* content_type, const char* extra_headers, const char* body);
int32_t sph_server_write_raw(int32_t client_fd, const uint8_t* data, int64_t len);
int32_t sph_server_poll_read(int32_t fd, int32_t timeout_ms);
int32_t sph_http_validate_request(const char* raw_req, int64_t* out_content_length);
int32_t sph_http_raw_request(const char* url, const char* method, const char* headers,
                             const char* body, int32_t timeout_sec,
                             int64_t* out_http_code, char** out_body, int64_t* out_len);
char* sph_http_get(const char* url);
char* sph_http_post(const char* url, const char* body);

// ============================================================================
// Panic & Error Handling Primitives (Result<T, E>)
// ============================================================================

void sph_panic(const char* msg);
void sph_print_backtrace(void);
void sph_trap_bounds(const char* file, int32_t line, int64_t index, int64_t len);
void sph_trap_null(const char* file, int32_t line);
void sph_install_crash_handler(void);
int32_t sph_test_exec(const char* name, void (*fn)(void), int32_t should_panic);
const char* sph_test_last_panic(void);
void sph_test_summary(int32_t total, int32_t passed, int32_t failed, int32_t ignored);

typedef struct {
    int32_t is_err;
    int32_t _reserved;
    char payload[];
} sph_result;

void* sph_result_create_ok(int64_t size, const void* val_ptr);
void* sph_result_create_err(int64_t size, const void* err_ptr);
int32_t sph_result_is_ok(void* res_ptr);
int32_t sph_result_is_err(void* res_ptr);
void* sph_result_unwrap(void* res_ptr);
void sph_result_destroy(void* res_ptr);

// ============================================================================
// SIMD (Single Instruction, Multiple Data) & CPU Feature Detection
// ============================================================================

typedef union sph_f32x4 {
    float f[4];
    struct { float x, y, z, w; };
} sph_f32x4;

typedef union sph_i32x4 {
    int32_t i[4];
    struct { int32_t x, y, z, w; };
} sph_i32x4;

typedef union sph_f64x2 {
    double d[2];
    struct { double x, y; };
} sph_f64x2;

typedef union sph_i64x2 {
    int64_t l[2];
    struct { int64_t x, y; };
} sph_i64x2;

// Feature Detection
int32_t sph_simd_has_sse(void);
int32_t sph_simd_has_sse2(void);
int32_t sph_simd_has_sse3(void);
int32_t sph_simd_has_sse41(void);
int32_t sph_simd_has_avx(void);
int32_t sph_simd_has_avx2(void);
int32_t sph_simd_has_neon(void);

// f32x4
void sph_simd_f32x4_construct(sph_f32x4* out, float x, float y, float z, float w);
void sph_simd_f32x4_splat(sph_f32x4* out, float val);
void sph_simd_f32x4_zero(sph_f32x4* out);
void sph_simd_f32x4_load(sph_f32x4* out, const float* ptr);
void sph_simd_f32x4_store(float* ptr, const sph_f32x4* vec);
float sph_simd_f32x4_get(const sph_f32x4* vec, int32_t index);
void sph_simd_f32x4_set(sph_f32x4* vec, int32_t index, float val);
void sph_simd_f32x4_add(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b);
void sph_simd_f32x4_sub(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b);
void sph_simd_f32x4_mul(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b);
void sph_simd_f32x4_div(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b);
void sph_simd_f32x4_sqrt(sph_f32x4* out, const sph_f32x4* vec);
void sph_simd_f32x4_abs(sph_f32x4* out, const sph_f32x4* vec);
void sph_simd_f32x4_min(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b);
void sph_simd_f32x4_max(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b);
float sph_simd_f32x4_sum(const sph_f32x4* vec);
float sph_simd_f32x4_dot(const sph_f32x4* a, const sph_f32x4* b);
char* sph_simd_f32x4_to_string(const sph_f32x4* vec);
void sph_println_f32x4(const sph_f32x4* vec);

// i32x4
void sph_simd_i32x4_construct(sph_i32x4* out, int32_t x, int32_t y, int32_t z, int32_t w);
void sph_simd_i32x4_splat(sph_i32x4* out, int32_t val);
void sph_simd_i32x4_zero(sph_i32x4* out);
void sph_simd_i32x4_load(sph_i32x4* out, const int32_t* ptr);
void sph_simd_i32x4_store(int32_t* ptr, const sph_i32x4* vec);
int32_t sph_simd_i32x4_get(const sph_i32x4* vec, int32_t index);
void sph_simd_i32x4_set(sph_i32x4* vec, int32_t index, int32_t val);
void sph_simd_i32x4_add(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b);
void sph_simd_i32x4_sub(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b);
void sph_simd_i32x4_mul(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b);
void sph_simd_i32x4_div(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b);
void sph_simd_i32x4_abs(sph_i32x4* out, const sph_i32x4* vec);
void sph_simd_i32x4_min(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b);
void sph_simd_i32x4_max(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b);
int32_t sph_simd_i32x4_sum(const sph_i32x4* vec);
int32_t sph_simd_i32x4_dot(const sph_i32x4* a, const sph_i32x4* b);
char* sph_simd_i32x4_to_string(const sph_i32x4* vec);
void sph_println_i32x4(const sph_i32x4* vec);

// f64x2
void sph_simd_f64x2_construct(sph_f64x2* out, double x, double y);
void sph_simd_f64x2_splat(sph_f64x2* out, double val);
void sph_simd_f64x2_zero(sph_f64x2* out);
void sph_simd_f64x2_load(sph_f64x2* out, const double* ptr);
void sph_simd_f64x2_store(double* ptr, const sph_f64x2* vec);
double sph_simd_f64x2_get(const sph_f64x2* vec, int32_t index);
void sph_simd_f64x2_set(sph_f64x2* vec, int32_t index, double val);
void sph_simd_f64x2_add(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b);
void sph_simd_f64x2_sub(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b);
void sph_simd_f64x2_mul(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b);
void sph_simd_f64x2_div(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b);
void sph_simd_f64x2_sqrt(sph_f64x2* out, const sph_f64x2* vec);
void sph_simd_f64x2_abs(sph_f64x2* out, const sph_f64x2* vec);
void sph_simd_f64x2_min(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b);
void sph_simd_f64x2_max(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b);
double sph_simd_f64x2_sum(const sph_f64x2* vec);
double sph_simd_f64x2_dot(const sph_f64x2* a, const sph_f64x2* b);
char* sph_simd_f64x2_to_string(const sph_f64x2* vec);
void sph_println_f64x2(const sph_f64x2* vec);

// i64x2
void sph_simd_i64x2_construct(sph_i64x2* out, int64_t x, int64_t y);
void sph_simd_i64x2_splat(sph_i64x2* out, int64_t val);
void sph_simd_i64x2_zero(sph_i64x2* out);
void sph_simd_i64x2_load(sph_i64x2* out, const int64_t* ptr);
void sph_simd_i64x2_store(int64_t* ptr, const sph_i64x2* vec);
int64_t sph_simd_i64x2_get(const sph_i64x2* vec, int32_t index);
void sph_simd_i64x2_set(sph_i64x2* vec, int32_t index, int64_t val);
void sph_simd_i64x2_add(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b);
void sph_simd_i64x2_sub(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b);
void sph_simd_i64x2_mul(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b);
void sph_simd_i64x2_div(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b);
void sph_simd_i64x2_abs(sph_i64x2* out, const sph_i64x2* vec);
void sph_simd_i64x2_min(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b);
void sph_simd_i64x2_max(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b);
int64_t sph_simd_i64x2_sum(const sph_i64x2* vec);
int64_t sph_simd_i64x2_dot(const sph_i64x2* a, const sph_i64x2* b);
char* sph_simd_i64x2_to_string(const sph_i64x2* vec);
void sph_println_i64x2(const sph_i64x2* vec);

// ============================================================================
// Binary Buffer (ByteBuffer) - Null-byte safe binary sequences
// ============================================================================

typedef struct {
    uint8_t* data;
    int64_t len;
    int64_t cap;
} sph_byte_buffer;

sph_byte_buffer* sph_buffer_alloc(int64_t capacity);
sph_byte_buffer* sph_buffer_from_raw(const uint8_t* ptr, int64_t len);
int64_t sph_buffer_len(const sph_byte_buffer* buf);
int64_t sph_buffer_cap(const sph_byte_buffer* buf);
uint8_t* sph_buffer_ptr(sph_byte_buffer* buf);
uint8_t sph_buffer_get_u8(const sph_byte_buffer* buf, int64_t offset);
void sph_buffer_set_u8(sph_byte_buffer* buf, int64_t offset, uint8_t val);
uint16_t sph_buffer_get_u16_le(const sph_byte_buffer* buf, int64_t offset);
void sph_buffer_set_u16_le(sph_byte_buffer* buf, int64_t offset, uint16_t val);
uint32_t sph_buffer_get_u32_le(const sph_byte_buffer* buf, int64_t offset);
void sph_buffer_set_u32_le(sph_byte_buffer* buf, int64_t offset, uint32_t val);
void sph_buffer_append(sph_byte_buffer* buf, const uint8_t* src, int64_t len);
void sph_buffer_write(sph_byte_buffer* buf, int64_t offset, const void* src, int64_t count);
void sph_buffer_read(const sph_byte_buffer* buf, int64_t offset, void* dst, int64_t count);
sph_byte_buffer* sph_buffer_slice(const sph_byte_buffer* buf, int64_t start, int64_t len);
void sph_buffer_free(sph_byte_buffer* buf);

#ifdef __cplusplus
}
#endif
