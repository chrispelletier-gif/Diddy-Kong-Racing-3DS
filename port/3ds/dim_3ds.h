#ifndef PORT_3DS_DIM_3DS_H
#define PORT_3DS_DIM_3DS_H

/* Dim mode: the Screen page's "Dim screens" row (dim_3ds.c). */
void dim_3ds_init(void);
int dim_3ds_mode(void);
void dim_3ds_step(int step);
const char *dim_3ds_value(void);
const char *dim_3ds_hint(void);
void dim_3ds_race(int racing);
void dim_3ds_touch(void);
void dim_3ds_tick(void);
void dim_3ds_away(int away);
/* DKR_DIM_SESSION: nonzero while dim mode holds a gsp::Lcd session (only with DKR_DIM_SESSION 0). */
int dim_3ds_session_open(void);

#endif
