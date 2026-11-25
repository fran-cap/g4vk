/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Public API of libg4val, the g4vk command-stream validator
 * (docs/design/batch-validator.md).  Front ends: the validating drm-shim
 * (P1), g4vk-batchcheck (P0 skeleton), tests.
 *
 * A struct g4val is one validation session (one process, one shim, one
 * tool invocation): options, the loaded genxml spec, the rule table state,
 * the de-duplicated findings, the optional record writer.  Each execbuf is
 * checked with g4val_check_execbuf(); findings accumulate until the
 * session is destroyed or the report is written.
 *
 * Threading: g4val_check_execbuf() serialises on a session mutex, so the
 * shim may call it from any thread.
 *
 * Internal contract between walker, rules and records: g4val_priv.h.
 */

#ifndef G4VAL_H
#define G4VAL_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "g4val_capture.h"

#ifdef __cplusplus
extern "C" {
#endif

struct g4val_spec;

/* --- severities and rules -------------------------------------------- */

/* Order matters: lower is worse.  The gate fails on everything but WARN. */
enum g4val_sev {
   G4VAL_SEV_HANG = 0,    /* measured hang on this hardware, or PRM text
                           * that names a hang */
   G4VAL_SEV_UNDEFINED,   /* PRM "must" / "UNDEFINED" */
   G4VAL_SEV_RENDER,      /* wrong output expected */
   G4VAL_SEV_ABI,         /* the kernel would reject or mis-relocate */
   G4VAL_SEV_WARN,        /* "should", crocus practice, unverified on GM45,
                           * tripwires */
   G4VAL_SEV_COUNT,
};

const char *g4val_sev_name(enum g4val_sev sev);      /* "HANG", ... */
char g4val_sev_letter(enum g4val_sev sev);           /* 'H','U','R','A','W' */

/* Rule ids, one per line of g4val_rules.def: G4VAL_RULE_O_01, ... */
enum g4val_rule_id {
#define G4VAL_RULE(ident, id, alias, sev, hooks, owner, status, name, source) \
   G4VAL_RULE_##ident,
#include "g4val_rules.def"
#undef G4VAL_RULE
   G4VAL_RULE_COUNT,
};

/* Implementation status of a rule (column 6 of g4val_rules.def). */
enum g4val_rule_status {
   G4VAL_STATUS_STUB = 0,  /* not implemented: never dispatched */
   G4VAL_STATUS_ACTIVE,
};

/* Public view of a rule table entry (struct g4val_rule in g4val_priv.h
 * adds the hook mask and the check function).
 */
struct g4val_rule_info {
   enum g4val_rule_id rule;
   const char *id;           /* stable, e.g. "O-04" */
   const char *alias;        /* e.g. "K-RELOC-VALUE", or "" */
   const char *name;         /* one line */
   enum g4val_sev sev;
   const char *owner;        /* "P3" */
   enum g4val_rule_status status;
   const char *source;       /* PRM / STATUS / code reference */
   uint32_t hooks;           /* G4VAL_ON_* (g4val_priv.h) */
};

uint32_t g4val_rule_count(void);
const struct g4val_rule_info *g4val_rule_info(enum g4val_rule_id rule);
/* By id string ("O-04") or alias ("K-RELOC-VALUE"); NULL if unknown. */
const struct g4val_rule_info *g4val_rule_find(const char *id);
/* `g4vk-batchcheck rules --list`: one line per rule, or a Markdown table
 * when @markdown (for driver/STATUS.md).
 */
void g4val_rules_print(FILE *out, bool markdown);

/* --- session ------------------------------------------------------------ */

/* struct g4val_options::flags */
#define G4VAL_OPT_ABORT        (1u << 0)  /* abort() on the first unwaived
                                           * finding above WARN (G4VAL_ABORT=1) */
#define G4VAL_OPT_NO_RULES     (1u << 1)  /* walk and record only */
#define G4VAL_OPT_QUIET        (1u << 2)  /* no stderr line per new finding */
#define G4VAL_OPT_DUMP_CONTEXT (1u << 3)  /* decoded packet neighbourhood in
                                           * text findings */
#define G4VAL_OPT_EVERY        (1u << 4)  /* no de-duplication: one finding
                                           * per occurrence, so that each
                                           * keeps its execbuf (the runner
                                           * attributes them to test cases) */

struct g4val_options {
   uint32_t pci_id;            /* 0: 0x2a42 */
   uint32_t flags;             /* G4VAL_OPT_* */
   /* Paths: NULL = off.  "%p" expands to the pid. */
   const char *findings_path;  /* G4VAL_FINDINGS: JSON lines, one per
                                * de-duplicated finding, at destroy */
   const char *waivers_path;   /* G4VAL_WAIVERS */
   const char *record_path;    /* G4VAL_RECORD: .g4rec (P5) */
   const char *capture_dir;    /* G4VAL_CAPTURE: .g4x of execbufs with
                                * findings (written by the front end) */
   /* G4VAL_RULES: comma-separated "-ID" disables, "+ID" enables, "ID"
    * selects only the listed ones; NULL = all active rules.
    */
   const char *rules;
   /* G4VAL_ONLY: "stream:seq" or "stream:seq-seq"; NULL = every execbuf. */
   const char *only;
   uint64_t aperture_limit;    /* K-12, bytes; G4VAL_APERTURE in MiB;
                                * 0: 256 MiB */
   /* G4VAL_WORKLOAD: name of the workload (test case, g4bench run) the
    * captures come from, matched by "case:" waivers; NULL = unknown.
    */
   const char *workload;
};

/* Defaults, then the G4VAL_* environment variables listed above. */
void g4val_options_init(struct g4val_options *opts);
void g4val_options_from_env(struct g4val_options *opts);

struct g4val;

/* NULL on failure (message in @err): spec load, waiver parse, record. */
struct g4val *g4val_create(const struct g4val_options *opts,
                           char *err, size_t err_size);
/* Writes the findings file (if any), closes the record. */
void g4val_destroy(struct g4val *v);

const struct g4val_spec *g4val_get_spec(const struct g4val *v);

/* Result of one execbuf. */
struct g4val_exec_result {
   int status;                     /* G4VAL_OK, or G4VAL_ERR_NOT_IMPLEMENTED
                                    * until P2 lands */
   bool skipped;                   /* filtered out by G4VAL_ONLY */
   bool walk_complete;             /* the walker reached the final
                                    * MI_BATCH_BUFFER_END */
   uint32_t packets, draws, blts;
   uint32_t findings;              /* new occurrences in this execbuf */
   uint32_t by_sev[G4VAL_SEV_COUNT];
   uint32_t unwaived_above_warn;   /* gate-relevant occurrences */
};

/* Walks the execbuf, runs every enabled rule, appends to the record. */
int g4val_check_execbuf(struct g4val *v, const struct g4val_capture *cap,
                        struct g4val_exec_result *res);

/* --- findings and report ------------------------------------------------ */

/* One de-duplicated finding (first occurrence; `count` occurrences). */
struct g4val_finding {
   enum g4val_rule_id rule;
   enum g4val_sev sev;
   uint64_t stream, seq;       /* execbuf of the first occurrence */
   uint64_t gtt;               /* address of the offending packet, or 0 */
   uint32_t bo_index;          /* object holding it, or G4VAL_NONE */
   uint32_t offset;            /* bytes in that object */
   uint32_t packet;            /* packet ordinal in the execbuf, or G4VAL_NONE */
   uint32_t draw;              /* draw ordinal, or G4VAL_NONE */
   const char *site;           /* "file:line func" of the packet, or NULL */
   const char *conflict_site;  /* of the packet that set the state it
                                * conflicts with, or NULL */
   const char *message;
   const char *label;          /* annotation label, or NULL */
   uint32_t count;
   bool waived;
   const char *waiver_reason;  /* when waived */
};

uint32_t g4val_finding_count(const struct g4val *v);
const struct g4val_finding *g4val_finding_get(const struct g4val *v,
                                              uint32_t index);

/* True if any unwaived finding has a severity other than WARN. */
bool g4val_gate_failed(const struct g4val *v);

/* Human-readable list, worst first. */
int g4val_report_text(const struct g4val *v, FILE *out);
/* One JSON object per line and finding. */
int g4val_report_jsonl(const struct g4val *v, FILE *out);
/* Counts per rule and severity, waived findings with their reasons. */
int g4val_report_summary(const struct g4val *v, FILE *out);

/* Waiver file: lines "rule-id  selector  reason", '#' comments; a reason
 * is required.  Selectors:
 *    GLOB            fnmatch over the site string "file:line func" of the
 *                    offending packet, or "?" for findings without a site
 *                    (annotation needed for a site)
 *    draw:internal   the finding's draw is annotated as a driver-internal
 *                    draw (G4VAL_ANN_DRAW_INTERNAL: clear, blit, copy,
 *                    depth/stencil write)
 *    case:GLOB       fnmatch over the workload name (opts->workload,
 *                    G4VAL_WORKLOAD) or the capture label; findings of
 *                    other workloads are not waived
 * Loaded by g4val_create() from opts->waivers_path; may be called again to
 * add a file.
 */
int g4val_waivers_load(struct g4val *v, const char *path,
                       char *err, size_t err_size);

/* --- printing ----------------------------------------------------------- */

/* g4val_print_capture() flags */
#define G4VAL_PRINT_FIELDS   (1u << 0)  /* every field of every packet */
#define G4VAL_PRINT_OBJECTS  (1u << 1)  /* object and relocation tables */
#define G4VAL_PRINT_NOOPS    (1u << 2)  /* every MI_NOOP, not runs */

/* Header, objects, and the command stream from the batch start, following
 * MI_BATCH_BUFFER_START into other objects of the execbuf, until
 * MI_BATCH_BUFFER_END.  A printer, not the walker: it checks nothing and
 * stops at the first undecodable header.
 */
int g4val_print_capture(const struct g4val_spec *spec,
                        const struct g4val_capture *cap, FILE *out,
                        unsigned flags);

/* --- differential mode (P5) --------------------------------------------- */

struct g4val_diff_summary {
   uint32_t execbufs_a, execbufs_b;
   uint32_t draws_compared;
   uint32_t diff_groups;       /* DIFF reports after grouping */
   uint32_t structure;         /* STRUCTURE reports */
};

/* `g4vk-batchcheck diff A.g4rec B.g4rec`: text to @out, machine-readable
 * lines to @jsonl (may be NULL).  0 when equal, 1 on any DIFF or
 * STRUCTURE, negative on error.
 */
int g4val_diff_files(const char *path_a, const char *path_b, FILE *out,
                     FILE *jsonl, struct g4val_diff_summary *summary);

#ifdef __cplusplus
}
#endif

#endif /* G4VAL_H */
