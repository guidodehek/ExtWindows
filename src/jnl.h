/* JBD2 journalling for efs. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef JNL_H
#define JNL_H
#include "efs.h"

typedef struct jnl jnl;

/* NULL with *why set if the journal cannot be written safely */
jnl *jnl_open(ext2_filsys fs, efs_dev *disk, const char **why);
void jnl_free(jnl *j);
int  jnl_dirty(const jnl *j);        /* the journal holds a transaction to replay */
int  jnl_replay(jnl *j);             /* only for transactions written by this code */
/* Records which blocks are in use; fresh ones can then skip the journal. */
void jnl_snapshot(jnl *j);
/* Notes what a block currently holds, so rewriting it unchanged costs no journal space. */
void jnl_seed(jnl *j, uint64_t block);
/* While attached, writes to this device are held in memory until jnl_commit. */
efs_dev *jnl_device(jnl *j);
int  jnl_commit(jnl *j);             /* journal, then write home; 0 on success */
size_t jnl_pending(const jnl *j);    /* blocks waiting */
size_t jnl_limit(const jnl *j);      /* commit once this many are waiting */
size_t jnl_chunk(const jnl *j);      /* largest data write to add in one step */
#endif
