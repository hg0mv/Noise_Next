/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rig.h - radio control through Hamlib rigctld (taken over from SSTV Next)
 *
 * The program normally starts and supervises its own rigctld (model, port and
 * baud chosen in the Radio dialog); a rigctld the user already runs can be
 * used instead. Noise Next only receives, so the PTT parts of SSTV Next are
 * left out. All calls are thread safe.
 */
#ifndef RIG_H
#define RIG_H

#include <stddef.h>

typedef struct { int id; char name[80]; } RigModel;

/* how the radio is reached through Hamlib */
enum { RIGC_OWN = 0, RIGC_EXTERNAL };     /* own rigctld / a running rigctld (host:port) */

/* settings, filled in by the program before rig_apply() */
extern int  rig_cfg_mode, rig_cfg_model, rig_cfg_baud, rig_cfg_dtr, rig_cfg_rts;
extern char rig_cfg_port[256], rig_cfg_server[80], rig_cfg_name[80];

extern volatile int rig_enabled;        /* 1: the link to rigctld is up */
extern char rig_status[200];            /* human readable state for the UI */
extern int  rig_lang;                   /* 0 Hungarian, 1 English messages */

/* model list from "rigctl -l" (for the dialog) */
extern RigModel *rig_models;
extern int rig_nmodels;
#define RIG_NBAUDS 7
extern const int rig_bauds[RIG_NBAUDS];   /* [0] = 0: Hamlib default rate */
void rig_load_models(void);

int  rig_server(char *host, size_t hn);   /* host of rig_cfg_server, returns the port */
int  rig_probe(int port);                 /* 1: something listens on 127.0.0.1:port */

int  rig_apply(void);        /* (re)start the link from rig_cfg_*; 0 = ok (blocks: up to seconds) */
void rig_apply_async(void);  /* the same in a background thread; rig_status shows the result */
int  rig_busy(void);         /* an apply is running */
void rig_shutdown(void);     /* stop rigctld, close the socket */

int  rig_cmd(const char *cmd);                       /* 0 = "RPRT 0" */
int  rig_query(const char *cmd, char *out, size_t n); /* the reply text; 0 = ok */
int  rig_get_freq(double *hz);                       /* 0 = ok */
/* one Hamlib level ("STRENGTH" ...): 0 = ok, -1 = no link, -2 = not reported */
int  rig_get_level(const char *name, double *v);

#endif
