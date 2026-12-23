#ifndef PORT_3DS_EXBANNER_3DS_H
#define PORT_3DS_EXBANNER_3DS_H

/* Banner B: the HOME menu's extended banner in the title's extdata (exbanner_3ds.c). */
int exbanner_3ds_present(void);
int exbanner_3ds_write(const unsigned char *rgba);
int exbanner_3ds_write_test(void);
int exbanner_3ds_remove(void);
void exbanner_3ds_clear_test(void);
const char *exbanner_3ds_status(void);

#endif
