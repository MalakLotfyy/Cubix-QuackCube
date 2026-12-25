#ifndef CUBE_CORE_H
#define CUBE_CORE_H

#include <linux/notifier.h>

/* Official Box Orientation Modes */
#define CUBE_MODE_NORMAL 0 /* Upright: Idle / Normal mode */
#define CUBE_MODE_STUDY  1 /* Right side: Study mode (Netfilter + Pomodoro) */
#define CUBE_MODE_EXTRA  2 /* Left side: Extra slot (Chill / Spotify mode) */
#define CUBE_MODE_CHILL  CUBE_MODE_EXTRA

/* Exported API from cube_core.ko */
int cube_register_notifier(struct notifier_block *nb);
int cube_unregister_notifier(struct notifier_block *nb);
int cube_get_mode(void);

#endif /* CUBE_CORE_H */