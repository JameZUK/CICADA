/* monline.h — what a caller tag records: the source line and file of the call site (sct_send, rf_tune, the codec writer, the
 * engine's sequence, the mutex trace, the two service descriptors). mon.h includes it; so does any host test that compiles
 * one of those units without mon.h.
 *   MON_LINE  the line: 0 in a parity build (-DMON_PARITY), so two trees that differ only in where lines fall (a comment
 *             rewrite) give byte-identical images; the real line in every other build.
 *   MON_FILE  the bare file name (__FILE_NAME__, GCC 12+): the same string wherever the unit sits in the tree, so moving a unit
 *             into a folder cannot change the image. */
#ifndef MONLINE_H
#define MONLINE_H
#ifdef MON_PARITY
#define MON_LINE 0
#else
#define MON_LINE __LINE__
#endif
#define MON_FILE __FILE_NAME__
#endif
