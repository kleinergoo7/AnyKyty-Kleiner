// FRIDA-VALIDATE
/*
 * contract_probe.c - runtime contract validation for the descriptor packer.
 *
 * Hooks the guest engine function at VA 0x175FE50 (RDI = 16-byte output,
 * RSI = input descriptor, RAX = caller value / return code) with frida-gum's
 * Interceptor, captures registers and the input/output buffers, and compares
 * the observed 16-byte result against an INDEPENDENT native reference
 * implementation of the documented contract.
 *
 * The reference is written from the documented contract (Ghidra decompile of
 * 0x175FE50 + docs/dev/experimental/L4_PROTOTYPE.md section 2.1), in C, with
 * no code shared with the L3 shadow path or with core/relinker/l4. It is a
 * separate translation unit and a separate implementation.
 *
 * Two ways to run:
 *   - executable: --selftest hooks a local toy function with the same
 *     signature and checks the capture/compare/aggregate logic, or
 *     --target <hex> hooks an address in the current process.
 *   - shared library (build with -DCONTRACT_PROBE_LIB): a constructor reads
 *     KYTY_CONTRACT_PROBE_* environment variables, hooks the target and a
 *     destructor prints the aggregate summary. Used via LD_PRELOAD.
 *
 * Safety: the probe only READS guest memory (through gum_memory_read_into,
 * which uses process_vm_readv and stops at the first unreadable page) and
 * never modifies registers, arguments or memory. A failed read is reported
 * as unreadable and skipped.
 *
 * Build: see tools/frida/run_probe.sh (links against the private frida-gum
 * development build; wxWindows 3.1 licence - private/dev builds only, not
 * shipped).
 */

#include <gum/gum.h>

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------------ */
/* Contract constants (documented in FRIDA_CONTRACT.md)                      */
/* ------------------------------------------------------------------------ */

#define PACKER_VA_DEFAULT       0x175FE50ull
#define TYPE_INDEX_VA_DEFAULT   0xA2C51A0ull
#define TYPE_ENTRIES_VA_DEFAULT 0xA2C5760ull

#define DESC_BYTES      0x28
#define TYPE_INDEX_BYTES (0x4e * 8)   /* types 0x00..0x4D, qword entries   */
#define TYPE_ENTRY_BYTES (0x40 * 10)  /* index = raw & 0x3F, 10-byte entry */

#define DESC_ERR_TYPE     0x8A6C0010u
#define DESC_ERR_ALIGN    0x8A6C0002u
#define DESC_ERR_NULLBASE 0x8A6C000Au
#define DESC_ERR_STRIDE   0x8A6C002Eu

/* ------------------------------------------------------------------------ */
/* Descriptor view (overlapped guest layout)                                 */
/* ------------------------------------------------------------------------ */

typedef struct
{
  uint64_t base;    /* +0x00 qword                                        */
  uint64_t field1;  /* +0x08 qword (low dword packed, high dword = type)   */
  uint32_t type;    /* +0x0C dword                                        */
  uint32_t field2;  /* +0x10 dword (low 12 bits packed)                    */
  uint32_t stride;  /* +0x14 dword                                        */
  uint64_t size;    /* +0x18 qword                                        */
  uint64_t field4;  /* +0x20 qword (low 2 bits packed, byte 4 = flags)     */
  uint8_t flags;    /* +0x24 byte                                        */
} DescFields;

static void
desc_from_bytes (const uint8_t * p, DescFields * f)
{
  uint64_t q1, q2, q4;

  memcpy (&f->base, p + 0x00, 8);
  memcpy (&q1, p + 0x08, 8);
  memcpy (&q2, p + 0x10, 8);
  memcpy (&f->size, p + 0x18, 8);
  memcpy (&q4, p + 0x20, 8);

  f->field1 = q1;
  f->type = (uint32_t) (q1 >> 32);
  f->field2 = (uint32_t) q2;
  f->stride = (uint32_t) (q2 >> 32);
  f->field4 = q4;
  f->flags = p[0x24];
}

/* ------------------------------------------------------------------------ */
/* Type table snapshot                                                       */
/* ------------------------------------------------------------------------ */

typedef struct
{
  uint8_t type_index[TYPE_INDEX_BYTES];
  uint8_t type_entries[TYPE_ENTRY_BYTES];
  gboolean available;
} TypeTable;

typedef struct
{
  uint32_t raw;
  uint32_t derived;
} TypeInfo;

static TypeTable g_types;

static TypeInfo
type_lookup (uint32_t type)
{
  TypeInfo info = { 0, 0 };
  const uint8_t * entry;

  if (!g_types.available || type > 0x4du)
    return info;

  /* The guest reads the low 32 bits of the qword at index*8. */
  memcpy (&info.raw, g_types.type_index + (size_t) type * 8, 4);
  if (info.raw >= 0x3du)
    return info;

  entry = g_types.type_entries + (size_t) (info.raw & 0x3fu) * 10;
  info.derived = (uint32_t) entry[3] << (entry[0] & 0x1fu);

  return info;
}

/* ------------------------------------------------------------------------ */
/* Independent native reference implementation                                */
/* ------------------------------------------------------------------------ */

typedef struct
{
  gboolean table_available;
  gboolean would_pack;   /* validations passed; words are meaningful */
  uint32_t code;         /* predicted return code (0 = would pack)     */
  uint32_t words[4];
} RefResult;

static void
put32le (uint8_t * p, uint32_t v)
{
  p[0] = (uint8_t) v;
  p[1] = (uint8_t) (v >> 8);
  p[2] = (uint8_t) (v >> 16);
  p[3] = (uint8_t) (v >> 24);
}

static void
words_to_bytes (const uint32_t words[4], uint8_t out[16])
{
  put32le (out + 0, words[0]);
  put32le (out + 4, words[1]);
  put32le (out + 8, words[2]);
  put32le (out + 12, words[3]);
}

/*
 * Reference implementation of the documented packer contract.
 *
 * The guest delegates a final range check to 0x1764420 (size-1, field2) and
 * only packs when it returns 0. That helper is not part of this contract, so
 * the reference assumes it succeeds; a guest non-zero return after all
 * contract validations passed is reported as CALLEE_REJECT, not as a
 * mismatch.
 */
static RefResult
ref_pack (const DescFields * f)
{
  RefResult r;
  TypeInfo info;
  uint32_t derived, gate, stride;
  uint64_t base, size;
  gboolean check_alignment = TRUE;

  memset (&r, 0, sizeof (r));
  r.table_available = g_types.available;

  if (f->type > 0x4du)
  {
    r.code = DESC_ERR_TYPE;
    return r;
  }

  if (!g_types.available)
    return r; /* cannot judge without the type table */

  info = type_lookup (f->type);
  derived = info.raw;
  gate = 0;
  size = f->size;

  if (info.raw < 0x3du)
  {
    derived = info.derived;
    gate = derived < 4u ? derived : 4u;
    if (size < (uint64_t) gate)
    {
      r.code = DESC_ERR_ALIGN;
      return r;
    }
  }
  else
  {
    derived = 0;
    gate = 0;
  }

  stride = f->stride;
  if (((gate - 1u) & stride) != 0u ||
      (stride != 0u && (f->flags & 4u) == 0u && stride < derived) ||
      (stride == 0u && (int32_t) (uint32_t) f->field4 == 0 &&
       derived != (uint32_t) f->field1))
  {
    r.code = DESC_ERR_STRIDE;
    return r;
  }

  base = f->base;
  if ((f->flags & 2u) == 0u)
  {
    if (base == 0u)
    {
      r.code = DESC_ERR_NULLBASE;
      return r;
    }
  }
  else if (base == 0u)
  {
    check_alignment = FALSE;
  }

  if (check_alignment && (((size - 1u) & base) != 0u))
  {
    r.code = DESC_ERR_ALIGN;
    return r;
  }

  r.would_pack = TRUE;
  r.words[0] = (uint32_t) base;
  r.words[1] = (uint32_t) (uint16_t) (base >> 32) |
      ((stride & 0x3fffu) << 16);
  r.words[2] = (uint32_t) f->field1;
  r.words[3] = ((uint32_t) f->type << 12) |
      ((uint32_t) f->field2 & 0xfffu) |
      (((uint32_t) f->field4 & 3u) << 28);
  if ((f->flags & 1u) != 0u)
  {
    r.words[1] |= 0x80000000u;
    r.words[3] |= 0x00e00000u;
  }

  return r;
}

/* ------------------------------------------------------------------------ */
/* Runtime state                                                             */
/* ------------------------------------------------------------------------ */

typedef enum
{
  VERDICT_PASS = 0,
  VERDICT_FAIL_OUTPUT,
  VERDICT_FAIL_ERROR,
  VERDICT_FAIL_GUEST_OK_REF_ERROR,
  VERDICT_FAIL_WRITE_ON_ERROR,
  VERDICT_CALLEE_REJECT,
  VERDICT_SKIP_UNREADABLE,
  VERDICT_SKIP_TYPE_TABLE,
  VERDICT_COUNT
} Verdict;

typedef struct
{
  uint64_t call_n;
  uint64_t out_ptr;
  uint64_t desc_ptr;
  uint64_t rax_in;
  gboolean desc_ok;
  gboolean out_before_ok;
  uint8_t desc[DESC_BYTES];
  uint8_t out_before[16];
} Frame;

typedef struct
{
  uint32_t code;
  uint64_t count;
} RetBucket;

typedef struct
{
  uint64_t verdict[VERDICT_COUNT];
  uint64_t out_written_on_success;
  uint64_t out_unchanged_on_error;
  uint64_t out_changed_on_error;
  RetBucket rets[16];
  guint n_rets;
  uint64_t ret_other;
  Verdict last_verdict;
  char last_detail[256];
} Stats;

static GMutex g_lock;
static Stats g_stats;
static FILE * g_log_file;
static gint g_call_counter;
static guint g_throttle_first = 32;
static guint g_throttle_every = 64;
static uint64_t g_failure_lines;
static GumInterceptor * g_interceptor;
static GumInvocationListener * g_listener;
static uint8_t g_fingerprint[16];
static gsize g_fingerprint_len;

static const char *
verdict_name (Verdict v)
{
  switch (v)
  {
    case VERDICT_PASS: return "PASS";
    case VERDICT_FAIL_OUTPUT: return "FAIL_OUTPUT";
    case VERDICT_FAIL_ERROR: return "FAIL_ERROR";
    case VERDICT_FAIL_GUEST_OK_REF_ERROR: return "FAIL_GUEST_OK_REF_ERROR";
    case VERDICT_FAIL_WRITE_ON_ERROR: return "FAIL_WRITE_ON_ERROR";
    case VERDICT_CALLEE_REJECT: return "CALLEE_REJECT";
    case VERDICT_SKIP_UNREADABLE: return "SKIP_UNREADABLE";
    case VERDICT_SKIP_TYPE_TABLE: return "SKIP_TYPE_TABLE";
    default: return "?";
  }
}

static gboolean
verdict_is_failure (Verdict v)
{
  return v == VERDICT_FAIL_OUTPUT || v == VERDICT_FAIL_ERROR ||
      v == VERDICT_FAIL_GUEST_OK_REF_ERROR || v == VERDICT_FAIL_WRITE_ON_ERROR;
}

static void
hex_bytes (const uint8_t * p, size_t n, char * out)
{
  static const char digits[] = "0123456789abcdef";
  size_t i;

  for (i = 0; i < n; i++)
  {
    out[i * 2] = digits[p[i] >> 4];
    out[i * 2 + 1] = digits[p[i] & 0xf];
  }
  out[n * 2] = '\0';
}

/*
 * Guarded read: gum_memory_read_into uses process_vm_readv on Linux and stops
 * at the first unreadable page (it never faults the caller). Returns TRUE only
 * when all requested bytes were readable.
 */
static gboolean
safe_read (uint64_t address, void * buffer, gsize len)
{
  if (address == 0)
    return FALSE;

  return gum_memory_read_into (GSIZE_TO_POINTER ((gsize) address), len,
      (guint8 *) buffer) == len;
}

static void
stats_note_ret (uint32_t code)
{
  guint i;

  for (i = 0; i < g_stats.n_rets; i++)
  {
    if (g_stats.rets[i].code == code)
    {
      g_stats.rets[i].count++;
      return;
    }
  }
  if (g_stats.n_rets < G_N_ELEMENTS (g_stats.rets))
  {
    g_stats.rets[g_stats.n_rets].code = code;
    g_stats.rets[g_stats.n_rets].count = 1;
    g_stats.n_rets++;
  }
  else
  {
    g_stats.ret_other++;
  }
}

static gboolean
should_log (uint64_t call_n)
{
  if (g_throttle_first > 0 && call_n <= g_throttle_first)
    return TRUE;
  if (g_throttle_every > 0 && (call_n % g_throttle_every) == 0)
    return TRUE;
  return FALSE;
}

/* ------------------------------------------------------------------------ */
/* Verdict computation                                                       */
/* ------------------------------------------------------------------------ */

static Verdict
classify (const Frame * fr, uint64_t ret, const uint8_t out_after[16],
    gboolean out_after_ok, char * detail, size_t detail_size)
{
  DescFields f;
  RefResult ref;
  uint32_t guest_code = (uint32_t) ret;
  uint8_t ref_bytes[16];
  char before_hex[33], after_hex[33], ref_hex[33];

  detail[0] = '\0';

  if (!fr->desc_ok)
    return VERDICT_SKIP_UNREADABLE;

  desc_from_bytes (fr->desc, &f);
  ref = ref_pack (&f);

  if (guest_code != 0 && fr->out_before_ok && out_after_ok &&
      memcmp (fr->out_before, out_after, 16) != 0)
    return VERDICT_FAIL_WRITE_ON_ERROR;

  if (ref.code != 0)
  {
    if (guest_code == ref.code)
      return VERDICT_PASS;
    if (guest_code == 0)
    {
      g_snprintf (detail, detail_size,
          " ref_error=0x%08x guest_ret=0x%08x", ref.code, guest_code);
      return VERDICT_FAIL_GUEST_OK_REF_ERROR;
    }
    g_snprintf (detail, detail_size,
        " ref_error=0x%08x guest_ret=0x%08x", ref.code, guest_code);
    return VERDICT_FAIL_ERROR;
  }

  if (!ref.table_available)
    return VERDICT_SKIP_TYPE_TABLE;

  if (guest_code != 0)
  {
    g_snprintf (detail, detail_size,
        " contract passed, guest returned 0x%08x (range check 0x1764420 or "
        "other post-validation reject)", guest_code);
    return VERDICT_CALLEE_REJECT;
  }

  if (!out_after_ok)
    return VERDICT_SKIP_UNREADABLE;

  words_to_bytes (ref.words, ref_bytes);
  if (memcmp (ref_bytes, out_after, 16) == 0)
    return VERDICT_PASS;

  hex_bytes (fr->out_before, 16, before_hex);
  hex_bytes (out_after, 16, after_hex);
  hex_bytes (ref_bytes, 16, ref_hex);
  g_snprintf (detail, detail_size,
      " before=%s after=%s ref=%s", before_hex, after_hex, ref_hex);

  return VERDICT_FAIL_OUTPUT;
}

/* ------------------------------------------------------------------------ */
/* Interceptor callbacks                                                     */
/* ------------------------------------------------------------------------ */

static void
probe_on_enter (GumInvocationContext * context, gpointer user_data)
{
  Frame * fr;

  (void) user_data;

  fr = gum_invocation_context_get_listener_invocation_data (context,
      sizeof (Frame));
  if (fr == NULL)
    return;

  memset (fr, 0, sizeof (*fr));
  fr->call_n = (uint64_t) (g_atomic_int_add (&g_call_counter, 1) + 1);
  fr->out_ptr = (uint64_t) GPOINTER_TO_SIZE (
      gum_invocation_context_get_nth_argument (context, 0));
  fr->desc_ptr = (uint64_t) GPOINTER_TO_SIZE (
      gum_invocation_context_get_nth_argument (context, 1));
  if (context->cpu_context != NULL)
    fr->rax_in = context->cpu_context->rax;

  fr->desc_ok = safe_read (fr->desc_ptr, fr->desc, sizeof (fr->desc));
  fr->out_before_ok = safe_read (fr->out_ptr, fr->out_before,
      sizeof (fr->out_before));
}

static void
probe_on_leave (GumInvocationContext * context, gpointer user_data)
{
  Frame * fr;
  uint64_t ret;
  uint8_t out_after[16];
  gboolean out_after_ok;
  Verdict verdict;
  char detail[256];
  DescFields f;
  RefResult ref;
  char before_hex[33], after_hex[33];
  char ref_words[40];
  gboolean log_it;
  guint tid, depth;

  (void) user_data;

  fr = gum_invocation_context_get_listener_invocation_data (context,
      sizeof (Frame));
  if (fr == NULL)
    return;

  ret = (uint64_t) GPOINTER_TO_SIZE (
      gum_invocation_context_get_return_value (context));
  out_after_ok = safe_read (fr->out_ptr, out_after, sizeof (out_after));

  verdict = classify (fr, ret, out_after, out_after_ok, detail,
      sizeof (detail));

  memset (&f, 0, sizeof (f));
  memset (&ref, 0, sizeof (ref));
  if (fr->desc_ok)
  {
    desc_from_bytes (fr->desc, &f);
    ref = ref_pack (&f);
  }

  tid = gum_invocation_context_get_thread_id (context);
  depth = gum_invocation_context_get_depth (context);

  g_mutex_lock (&g_lock);

  g_stats.verdict[verdict]++;
  g_stats.last_verdict = verdict;
  g_strlcpy (g_stats.last_detail, detail, sizeof (g_stats.last_detail));
  stats_note_ret ((uint32_t) ret);

  if ((uint32_t) ret == 0)
  {
    if (out_after_ok && fr->out_before_ok &&
        memcmp (fr->out_before, out_after, 16) != 0)
      g_stats.out_written_on_success++;
  }
  else if (out_after_ok && fr->out_before_ok)
  {
    if (memcmp (fr->out_before, out_after, 16) == 0)
      g_stats.out_unchanged_on_error++;
    else
      g_stats.out_changed_on_error++;
  }

  log_it = should_log (fr->call_n);
  if (verdict_is_failure (verdict) && g_failure_lines < 256)
  {
    log_it = TRUE;
    g_failure_lines++;
  }

  if (log_it)
  {
    hex_bytes (fr->out_before, 16, before_hex);
    hex_bytes (out_after, 16, after_hex);
    g_snprintf (ref_words, sizeof (ref_words),
        "%08x.%08x.%08x.%08x", ref.words[0], ref.words[1], ref.words[2],
        ref.words[3]);

    fprintf (g_log_file,
        "FRIDA-VALIDATE call=%" PRIu64 " tid=%u depth=%u pid=%d "
        "in{rdi=0x%" PRIx64 " rsi=0x%" PRIx64 " rax=0x%" PRIx64 "} "
        "desc{ok=%d base=0x%" PRIx64 " f1=0x%" PRIx64 " type=0x%x "
        "f2=0x%x stride=0x%x size=0x%" PRIx64 " f4=0x%" PRIx64
        " flags=0x%x} "
        "ret=0x%" PRIx64 " out{before=%s after=%s} "
        "ref{code=0x%x pack=%d words=%s} verdict=%s%s\n",
        fr->call_n, tid, depth, (int) getpid (),
        fr->out_ptr, fr->desc_ptr, fr->rax_in,
        fr->desc_ok ? 1 : 0, f.base, f.field1, f.type, f.field2, f.stride,
        f.size, f.field4, f.flags,
        ret, before_hex, after_hex,
        ref.code, ref.would_pack ? 1 : 0, ref_words,
        verdict_name (verdict), detail);
  }

  g_mutex_unlock (&g_lock);
}

/* ------------------------------------------------------------------------ */
/* Attach / summary                                                          */
/* ------------------------------------------------------------------------ */

static gboolean
probe_attach (uint64_t target)
{
  GumAttachReturn ar;
  GumPageProtection prot;

  if (!gum_memory_query_protection (GSIZE_TO_POINTER ((gsize) target), &prot) ||
      (prot & GUM_PAGE_EXECUTE) == 0)
  {
    fprintf (g_log_file,
        "FRIDA-VALIDATE attach refused: target 0x%" PRIx64
        " is not mapped executable\n", target);
    return FALSE;
  }

  if (g_fingerprint_len > 0)
  {
    uint8_t head[16];
    char head_hex[33];

    if (!safe_read (target, head, g_fingerprint_len) ||
        memcmp (head, g_fingerprint, g_fingerprint_len) != 0)
    {
      memset (head, 0, sizeof (head));
      safe_read (target, head, g_fingerprint_len);
      hex_bytes (head, g_fingerprint_len, head_hex);
      fprintf (g_log_file,
          "FRIDA-VALIDATE attach refused: prologue fingerprint mismatch at "
          "0x%" PRIx64 " (got %s)\n", target, head_hex);
      return FALSE;
    }
  }

  g_interceptor = gum_interceptor_obtain ();
  g_listener = gum_make_call_listener (probe_on_enter, probe_on_leave, NULL,
      NULL);

  gum_interceptor_begin_transaction (g_interceptor);
  ar = gum_interceptor_attach (g_interceptor,
      GSIZE_TO_POINTER ((gsize) target), g_listener, NULL);
  gum_interceptor_end_transaction (g_interceptor);

  if (ar != GUM_ATTACH_OK)
  {
    fprintf (g_log_file,
        "FRIDA-VALIDATE attach failed at 0x%" PRIx64 " (GumAttachReturn %d)\n",
        target, (int) ar);
    return FALSE;
  }

  fprintf (g_log_file, "FRIDA-VALIDATE attached to 0x%" PRIx64 " pid=%d\n",
      target, (int) getpid ());

  return TRUE;
}

#ifndef CONTRACT_PROBE_LIB
static void
probe_detach (void)
{
  if (g_interceptor == NULL || g_listener == NULL)
    return;

  gum_interceptor_detach (g_interceptor, g_listener);
  g_object_unref (g_listener);
  g_object_unref (g_interceptor);
  g_listener = NULL;
  g_interceptor = NULL;
}
#endif

static void
print_summary (void)
{
  guint i;
  guint64 calls;
  guint64 total_verdicts = 0;

  calls = (guint64) g_atomic_int_get (&g_call_counter);

  g_mutex_lock (&g_lock);

  fprintf (g_log_file,
      "FRIDA-VALIDATE-SUMMARY pid=%d calls=%" PRIu64 "\n",
      (int) getpid (), calls);

  for (i = 0; i < VERDICT_COUNT; i++)
    total_verdicts += g_stats.verdict[i];

  for (i = 0; i < VERDICT_COUNT; i++)
  {
    if (g_stats.verdict[i] != 0)
      fprintf (g_log_file, "  verdict[%s]=%" PRIu64 "\n",
          verdict_name ((Verdict) i), g_stats.verdict[i]);
  }

  fprintf (g_log_file,
      "  checked=%" PRIu64 " out_written_on_success=%" PRIu64
      " out_unchanged_on_error=%" PRIu64 " out_changed_on_error=%" PRIu64
      "\n",
      total_verdicts, g_stats.out_written_on_success,
      g_stats.out_unchanged_on_error, g_stats.out_changed_on_error);

  for (i = 0; i < g_stats.n_rets; i++)
    fprintf (g_log_file, "  ret[0x%08x]=%" PRIu64 "\n",
        g_stats.rets[i].code, g_stats.rets[i].count);
  if (g_stats.ret_other != 0)
    fprintf (g_log_file, "  ret[other]=%" PRIu64 "\n", g_stats.ret_other);

  g_mutex_unlock (&g_lock);
}

#ifndef CONTRACT_PROBE_LIB
/* ------------------------------------------------------------------------ */
/* Self test: toy function with the same signature                            */
/* ------------------------------------------------------------------------ */

typedef struct
{
  const char * name;
  uint8_t desc[DESC_BYTES];
  uint64_t toy_ret;
  uint8_t toy_out[16];
  gboolean toy_write_out;
  gboolean desc_readable;
  Verdict expect;
} SelfCase;

static const SelfCase * g_self_case;

__attribute__((noinline))
static uint64_t
toy_packer (uint64_t out, uint64_t desc)
{
  const SelfCase * c = g_self_case;

  (void) desc;

  if (c->toy_write_out && out != 0)
    memcpy (GSIZE_TO_POINTER ((gsize) out), c->toy_out, 16);

  return c->toy_ret;
}

static void
put32le_at (uint8_t * p, size_t off, uint32_t v)
{
  put32le (p + off, v);
}

static void
put64le_at (uint8_t * p, size_t off, uint64_t v)
{
  uint32_t lo = (uint32_t) v;
  uint32_t hi = (uint32_t) (v >> 32);

  put32le (p + off, lo);
  put32le (p + off + 4, hi);
}

static uint8_t g_self_type_index[TYPE_INDEX_BYTES];
static uint8_t g_self_type_entries[TYPE_ENTRY_BYTES];

static void
build_self_type_table (void)
{
  memset (g_self_type_index, 0, sizeof (g_self_type_index));
  memset (g_self_type_entries, 0, sizeof (g_self_type_entries));

  /* index 0: shift 2, value 0x10 -> derived 0x40, gate 4 */
  g_self_type_entries[0] = 2;
  g_self_type_entries[3] = 0x10;
  /* index 5: shift 0, value 3 -> derived 3, gate 3 */
  g_self_type_entries[5 * 10] = 0;
  g_self_type_entries[5 * 10 + 3] = 3;
  /* index 0x3C: shift 1, value 1 -> derived 2, gate 2 */
  g_self_type_entries[0x3C * 10] = 1;
  g_self_type_entries[0x3C * 10 + 3] = 1;

  /* type 1 -> raw 0 (entry 0); type 2 -> raw 5; type 3 -> raw 0x3C;
   * type 4 -> raw 0x3D (derived 0) */
  put32le_at (g_self_type_index, 2 * 8, 5);
  put32le_at (g_self_type_index, 3 * 8, 0x3Cu);
  put32le_at (g_self_type_index, 4 * 8, 0x3Du);
}

static uint64_t
selftest_run_case (const SelfCase * c, uint64_t out_pattern)
{
  uint8_t out[16];
  uint64_t desc_ptr;

  g_self_case = c;

  memset (out, 0, sizeof (out));
  put64le_at (out, 0, out_pattern);
  put64le_at (out, 8, out_pattern ^ 0xA5A5A5A5A5A5A5A5ull);

  desc_ptr = c->desc_readable ? (uint64_t) GPOINTER_TO_SIZE (c->desc) : 1;

  g_stats.last_verdict = VERDICT_COUNT;
  toy_packer ((uint64_t) GPOINTER_TO_SIZE (out), desc_ptr);

  return (uint64_t) g_stats.last_verdict;
}

static int
selftest_run (void)
{
  SelfCase cases[16];
  guint n = 0;
  guint i;
  guint failures = 0;
  uint8_t valid_desc[DESC_BYTES];
  uint8_t expect_out[16];
  uint32_t words[4];

  gum_init ();

  build_self_type_table ();
  memcpy (g_types.type_index, g_self_type_index, sizeof (g_types.type_index));
  memcpy (g_types.type_entries, g_self_type_entries,
      sizeof (g_types.type_entries));
  g_types.available = TRUE;

  g_throttle_first = 1000;
  g_throttle_every = 1;

  if (!probe_attach ((uint64_t) GPOINTER_TO_SIZE (toy_packer)))
    return 1;

  /* ---- case: valid basic ---- */
  memset (valid_desc, 0, sizeof (valid_desc));
  put64le_at (valid_desc, 0x00, 0x1000);
  put64le_at (valid_desc, 0x08, 0x0000000212345678ull); /* field1, type 2 */
  put64le_at (valid_desc, 0x10, 0xABC);          /* field2; stride 0 */
  put32le_at (valid_desc, 0x14, 8);              /* stride */
  put64le_at (valid_desc, 0x18, 0x100);          /* size */
  put64le_at (valid_desc, 0x20, 2);              /* field4 */
  valid_desc[0x24] = 0;                          /* flags */

  words[0] = 0x00001000u;
  words[1] = 0x00080000u;
  words[2] = 0x12345678u;
  words[3] = 0x20002ABCu;
  words_to_bytes (words, expect_out);

  cases[n].name = "valid_basic";
  memcpy (cases[n].desc, valid_desc, sizeof (valid_desc));
  cases[n].toy_ret = 0;
  memcpy (cases[n].toy_out, expect_out, 16);
  cases[n].toy_write_out = TRUE;
  cases[n].desc_readable = TRUE;
  cases[n].expect = VERDICT_PASS;
  n++;

  /* ---- case: valid, flags bit0 sets tag bits ---- */
  cases[n] = cases[n - 1];
  cases[n].name = "valid_flag1_tags";
  cases[n].desc[0x24] = 1;
  words[1] |= 0x80000000u;
  words[3] |= 0x00E00000u;
  words_to_bytes (words, cases[n].toy_out);
  cases[n].expect = VERDICT_PASS;
  n++;

  /* ---- case: flags bit1, base 0 skips null/alignment checks ---- */
  cases[n].name = "valid_flags2_base0";
  memset (cases[n].desc, 0, sizeof (cases[n].desc));
  put64le_at (cases[n].desc, 0x00, 0);
  put64le_at (cases[n].desc, 0x08, 0x00000002CAFEBABEull); /* type 2 */
  put64le_at (cases[n].desc, 0x10, 0x55);
  put32le_at (cases[n].desc, 0x14, 8);
  put64le_at (cases[n].desc, 0x18, 0x100);
  put64le_at (cases[n].desc, 0x20, 1);
  cases[n].desc[0x24] = 2;
  words[0] = 0;
  words[1] = 0x00080000u;
  words[2] = 0xCAFEBABEu;
  words[3] = 0x10002055u;
  words_to_bytes (words, cases[n].toy_out);
  cases[n].toy_ret = 0;
  cases[n].toy_write_out = TRUE;
  cases[n].desc_readable = TRUE;
  cases[n].expect = VERDICT_PASS;
  n++;

  /* ---- case: corrupted toy output must be detected ---- */
  cases[n] = cases[0];
  cases[n].name = "corrupt_output";
  cases[n].toy_out[15] ^= 0x01;
  cases[n].expect = VERDICT_FAIL_OUTPUT;
  n++;

  /* ---- case: type error, guest agrees ---- */
  cases[n].name = "type_error_agrees";
  memset (cases[n].desc, 0, sizeof (cases[n].desc));
  put32le_at (cases[n].desc, 0x0C, 0x4E);
  cases[n].toy_ret = DESC_ERR_TYPE;
  cases[n].toy_write_out = FALSE;
  cases[n].desc_readable = TRUE;
  cases[n].expect = VERDICT_PASS;
  n++;

  /* ---- case: type error but guest reports success ---- */
  cases[n] = cases[n - 1];
  cases[n].name = "type_error_guest_ok";
  memset (cases[n].toy_out, 0, 16);
  cases[n].toy_ret = 0;
  cases[n].toy_write_out = TRUE;
  cases[n].expect = VERDICT_FAIL_GUEST_OK_REF_ERROR;
  n++;

  /* ---- case: stride error, guest agrees ---- */
  cases[n] = cases[0];
  cases[n].name = "stride_error_agrees";
  put32le_at (cases[n].desc, 0x14, 2);   /* gate 4 -> (4-1)&2 != 0 */
  cases[n].toy_ret = DESC_ERR_STRIDE;
  cases[n].toy_write_out = FALSE;
  cases[n].expect = VERDICT_PASS;
  n++;

  /* ---- case: stride error, guest returns another code ---- */
  cases[n] = cases[n - 1];
  cases[n].name = "stride_error_guest_other";
  cases[n].toy_ret = DESC_ERR_ALIGN;
  cases[n].expect = VERDICT_FAIL_ERROR;
  n++;

  /* ---- case: null base, guest agrees ---- */
  cases[n] = cases[0];
  cases[n].name = "null_base_agrees";
  put64le_at (cases[n].desc, 0x00, 0);
  cases[n].toy_ret = DESC_ERR_NULLBASE;
  cases[n].toy_write_out = FALSE;
  cases[n].expect = VERDICT_PASS;
  n++;

  /* ---- case: contract passed, guest rejects in the range check ---- */
  cases[n] = cases[0];
  cases[n].name = "callee_reject";
  cases[n].toy_ret = 0x8A6C0001u;
  cases[n].toy_write_out = FALSE;
  cases[n].expect = VERDICT_CALLEE_REJECT;
  n++;

  /* ---- case: unreadable descriptor is skipped, never crashes ---- */
  cases[n] = cases[0];
  cases[n].name = "unreadable_desc";
  cases[n].desc_readable = FALSE;
  cases[n].toy_ret = 0;
  cases[n].toy_write_out = FALSE;
  cases[n].expect = VERDICT_SKIP_UNREADABLE;
  n++;

  /* ---- case: unreadable output is skipped ---- */
  cases[n] = cases[0];
  cases[n].name = "unreadable_out";
  cases[n].toy_write_out = FALSE;
  cases[n].expect = VERDICT_SKIP_UNREADABLE;
  n++;

  /* ---- case: guest writes output on error ---- */
  cases[n] = cases[4];
  cases[n].name = "write_on_error";
  memset (cases[n].toy_out, 0xAA, 16);
  cases[n].toy_write_out = TRUE;
  cases[n].expect = VERDICT_FAIL_WRITE_ON_ERROR;
  n++;

  for (i = 0; i < n; i++)
  {
    uint64_t out_pattern = 0x1122334455667788ull;
    uint64_t got;

    if (strcmp (cases[i].name, "unreadable_out") == 0)
    {
      g_self_case = &cases[i];
      g_stats.last_verdict = VERDICT_COUNT;
      toy_packer (1 /* unmapped output pointer */, (uint64_t)
          GPOINTER_TO_SIZE (cases[i].desc));
      got = (uint64_t) g_stats.last_verdict;
    }
    else
    {
      got = selftest_run_case (&cases[i], out_pattern);
    }

    if (got == (uint64_t) cases[i].expect)
    {
      fprintf (g_log_file, "SELFTEST ok   %-24s verdict=%s\n", cases[i].name,
          verdict_name ((Verdict) got));
    }
    else
    {
      fprintf (g_log_file, "SELFTEST FAIL %-24s expected=%s got=%s\n",
          cases[i].name, verdict_name (cases[i].expect),
          verdict_name ((Verdict) got));
      failures++;
    }
  }

  print_summary ();
  probe_detach ();

  fprintf (g_log_file, "SELFTEST %s (%u cases, %u failures)\n",
      failures == 0 ? "PASS" : "FAIL", n, failures);

  return failures == 0 ? 0 : 1;
}

#endif /* !CONTRACT_PROBE_LIB */

/* ------------------------------------------------------------------------ */
/* Configuration                                                             */
/* ------------------------------------------------------------------------ */

static void
configure_log (const char * path)
{
  if (path == NULL || *path == '\0' || strcmp (path, "stderr") == 0)
    g_log_file = stderr;
  else if (strcmp (path, "stdout") == 0)
    g_log_file = stdout;
  else
  {
    g_log_file = fopen (path, "a");
    if (g_log_file == NULL)
    {
      fprintf (stderr, "contract_probe: cannot open %s: %s\n", path,
          strerror (errno));
      g_log_file = stderr;
    }
  }
}

static void
configure_throttle (const char * spec)
{
  guint first = 0, every = 0;

  if (spec == NULL || *spec == '\0')
    return;
  if (strcmp (spec, "all") == 0)
  {
    g_throttle_first = G_MAXUINT;
    g_throttle_every = 1;
    return;
  }
  if (strcmp (spec, "none") == 0)
  {
    g_throttle_first = 0;
    g_throttle_every = 0;
    return;
  }
  if (sscanf (spec, "%u:%u", &first, &every) == 2 ||
      sscanf (spec, "%u", &first) == 1)
  {
    g_throttle_first = first;
    g_throttle_every = every;
  }
}

static gboolean
parse_fingerprint (const char * spec)
{
  const char * p;
  int hi = -1;
  gsize n = 0;

  g_fingerprint_len = 0;
  if (spec == NULL)
    return FALSE;

  /* Hex pairs, separators (':', ',', space, ...) ignored: "55:48" / "5548". */
  for (p = spec; *p != '\0'; p++)
  {
    int v;
    char c = *p;

    if (c >= '0' && c <= '9')
      v = c - '0';
    else if (c >= 'a' && c <= 'f')
      v = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
      v = c - 'A' + 10;
    else
      continue;

    if (hi < 0)
      hi = v;
    else
    {
      if (n < sizeof (g_fingerprint))
        g_fingerprint[n++] = (uint8_t) ((hi << 4) | v);
      hi = -1;
    }
  }

  g_fingerprint_len = n;
  return n > 0;
}

static gboolean
snapshot_type_table (uint64_t index_va, uint64_t entries_va)
{
  g_types.available = FALSE;

  if (index_va == 0 || entries_va == 0)
    return FALSE;

  if (!safe_read (index_va, g_types.type_index, sizeof (g_types.type_index)) ||
      !safe_read (entries_va, g_types.type_entries,
          sizeof (g_types.type_entries)))
  {
    fprintf (g_log_file,
        "FRIDA-VALIDATE type table not readable (index=0x%" PRIx64
        " entries=0x%" PRIx64 "); output comparison will be skipped\n",
        index_va, entries_va);
    return FALSE;
  }

  g_types.available = TRUE;
  return TRUE;
}

static void
init_state (void)
{
  g_mutex_init (&g_lock);
  g_log_file = stderr;
}

static void
configure_target (uint64_t target, uint64_t index_va, uint64_t entries_va)
{
  snapshot_type_table (index_va, entries_va);
  probe_attach (target);
}

/* ------------------------------------------------------------------------ */
/* Shared-library (LD_PRELOAD) mode                                          */
/* ------------------------------------------------------------------------ */

#ifdef CONTRACT_PROBE_LIB

static uint64_t
env_u64 (const char * name, uint64_t fallback)
{
  const char * v = g_getenv (name);
  char * end = NULL;
  uint64_t parsed;

  if (v == NULL || *v == '\0')
    return fallback;

  parsed = g_ascii_strtoull (v, &end, 0);
  if (end == v)
    return fallback;

  return parsed;
}

__attribute__((constructor))
static void
contract_probe_ctor (void)
{
  const char * off;
  uint64_t va, bias, target, index_va, entries_va;

  init_state ();

  off = g_getenv ("KYTY_CONTRACT_PROBE_OFF");
  if (off != NULL && *off != '\0' && strcmp (off, "0") != 0)
    return;

  configure_log (g_getenv ("KYTY_CONTRACT_PROBE_OUT"));
  configure_throttle (g_getenv ("KYTY_CONTRACT_PROBE_THROTTLE"));
  parse_fingerprint (g_getenv ("KYTY_CONTRACT_PROBE_FINGERPRINT"));

  gum_init ();

  va = env_u64 ("KYTY_CONTRACT_PROBE_VA", PACKER_VA_DEFAULT);
  bias = env_u64 ("KYTY_CONTRACT_PROBE_BIAS", 0);
  target = env_u64 ("KYTY_CONTRACT_PROBE_TARGET", va + bias);

  index_va = env_u64 ("KYTY_CONTRACT_PROBE_TYPE_INDEX",
      TYPE_INDEX_VA_DEFAULT + bias);
  entries_va = env_u64 ("KYTY_CONTRACT_PROBE_TYPE_ENTRIES",
      TYPE_ENTRIES_VA_DEFAULT + bias);

  fprintf (g_log_file,
      "FRIDA-VALIDATE ctor pid=%d target=0x%" PRIx64 " type_index=0x%" PRIx64
      " type_entries=0x%" PRIx64 " throttle=%u:%u\n",
      (int) getpid (), target, index_va, entries_va,
      g_throttle_first, g_throttle_every);

  configure_target (target, index_va, entries_va);
}

__attribute__((destructor))
static void
contract_probe_dtor (void)
{
  print_summary ();
  /* No detach on process teardown: other threads may still be running. */
}

#else /* !CONTRACT_PROBE_LIB */

/* ------------------------------------------------------------------------ */
/* Executable mode                                                           */
/* ------------------------------------------------------------------------ */

static void
usage (const char * argv0)
{
  fprintf (stderr,
      "usage: %s [options]\n"
      "\n"
      "  --selftest                 hook a local toy function and verify the\n"
      "                             capture/compare/aggregate logic\n"
      "  --target <hex> [--seconds N]\n"
      "                             hook an address in this process, then run\n"
      "                             for N seconds (default 5) and summarize\n"
      "  --va <hex> --bias <hex>    alternative to --target (default VA\n"
      "                             0x%llx, bias 0)\n"
      "  --type-index <hex>         type index table (default 0x%llx + bias)\n"
      "  --type-entries <hex>       10-byte type entries (default 0x%llx + bias)\n"
      "  --throttle <first:every>|all|none   log throttling (default 32:64)\n"
      "  --fingerprint <hex pairs>  refuse to attach unless the target prologue\n"
      "                             matches (e.g. 55:48)\n"
      "  --out <path>|stderr|stdout  log destination (default stderr)\n"
      "\n"
      "In-game mode is the shared library build (-DCONTRACT_PROBE_LIB),\n"
      "loaded with LD_PRELOAD; see tools/frida/run_probe.sh.\n",
      argv0, (unsigned long long) PACKER_VA_DEFAULT,
      (unsigned long long) TYPE_INDEX_VA_DEFAULT,
      (unsigned long long) TYPE_ENTRIES_VA_DEFAULT);
}

int
main (int argc, char ** argv)
{
  gboolean selftest = FALSE;
  gboolean have_target = FALSE;
  uint64_t target = 0;
  uint64_t va = PACKER_VA_DEFAULT;
  uint64_t bias = 0;
  uint64_t index_va = 0;
  uint64_t entries_va = 0;
  guint seconds = 5;
  int i;

  init_state ();

  for (i = 1; i < argc; i++)
  {
    if (strcmp (argv[i], "--selftest") == 0)
      selftest = TRUE;
    else if (strcmp (argv[i], "--target") == 0 && i + 1 < argc)
      target = g_ascii_strtoull (argv[++i], NULL, 0), have_target = TRUE;
    else if (strcmp (argv[i], "--va") == 0 && i + 1 < argc)
      va = g_ascii_strtoull (argv[++i], NULL, 0);
    else if (strcmp (argv[i], "--bias") == 0 && i + 1 < argc)
      bias = g_ascii_strtoull (argv[++i], NULL, 0);
    else if (strcmp (argv[i], "--type-index") == 0 && i + 1 < argc)
      index_va = g_ascii_strtoull (argv[++i], NULL, 0);
    else if (strcmp (argv[i], "--type-entries") == 0 && i + 1 < argc)
      entries_va = g_ascii_strtoull (argv[++i], NULL, 0);
    else if (strcmp (argv[i], "--throttle") == 0 && i + 1 < argc)
      configure_throttle (argv[++i]);
    else if (strcmp (argv[i], "--fingerprint") == 0 && i + 1 < argc)
      parse_fingerprint (argv[++i]);
    else if (strcmp (argv[i], "--out") == 0 && i + 1 < argc)
      configure_log (argv[++i]);
    else if (strcmp (argv[i], "--seconds") == 0 && i + 1 < argc)
      seconds = (guint) g_ascii_strtoull (argv[++i], NULL, 0);
    else if (strcmp (argv[i], "--help") == 0 || strcmp (argv[i], "-h") == 0)
    {
      usage (argv[0]);
      return 0;
    }
    else
    {
      fprintf (stderr, "contract_probe: unknown option %s\n", argv[i]);
      usage (argv[0]);
      return 2;
    }
  }

  if (selftest)
    return selftest_run ();

  if (!have_target && (va != PACKER_VA_DEFAULT || bias != 0))
  {
    target = va + bias;
    have_target = TRUE;
  }

  if (!have_target)
  {
    usage (argv[0]);
    return 2;
  }

  if (index_va == 0)
    index_va = TYPE_INDEX_VA_DEFAULT + bias;
  if (entries_va == 0)
    entries_va = TYPE_ENTRIES_VA_DEFAULT + bias;

  gum_init ();
  configure_target (target, index_va, entries_va);

  fprintf (g_log_file, "FRIDA-VALIDATE running for %u seconds\n", seconds);
  g_usleep ((gulong) seconds * G_USEC_PER_SEC);

  print_summary ();
  probe_detach ();

  return 0;
}

#endif /* CONTRACT_PROBE_LIB */
