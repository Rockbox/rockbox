/* Zen Vision:M hardware key click: the PIC drives the buzzer. */
#ifndef PIEZO_H
#define PIEZO_H
#include <stdbool.h>
void piezo_init(void);
void piezo_button_beep(bool beep, bool force);
#endif
