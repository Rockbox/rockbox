/*
 * Rockbox virtual platform (RBVP): FM tuner.
 */
#ifndef _RBVP_TUNER_H_
#define _RBVP_TUNER_H_

void rbvp_tuner_init(void);
int rbvp_tuner_set(int setting, int value);
int rbvp_tuner_get(int setting);

#ifndef CONFIG_TUNER_MULTI
#define tuner_set rbvp_tuner_set
#define tuner_get rbvp_tuner_get
#endif

#endif /* _RBVP_TUNER_H_ */
