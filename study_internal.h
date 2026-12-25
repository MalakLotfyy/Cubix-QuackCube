#ifndef STUDY_INTERNAL_H
#define STUDY_INTERNAL_H

/* Kenzy implements these in study_netfilter.c */
int study_netfilter_init(void);
void study_netfilter_exit(void);
void study_netfilter_set_active(int active); /* 1 = block, 0 = allow */
int study_netfilter_get_blocked_count(void);
void study_netfilter_reset_count(void);

/* Zeina implements these in study_pomodoro.c */
int study_pomodoro_init(int work_seconds, int rest_seconds);
void study_pomodoro_exit(void);
void study_pomodoro_start(void);
void study_pomodoro_stop(void);
const char *study_pomodoro_get_state_str(void); /* "IDLE", "WORK", "REST" */
int study_pomodoro_get_remaining_sec(void);

#endif
