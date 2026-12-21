#include <spawn.h>

static inline void restoremousecursor(void) {
	if (!(win.mode & MODE_MOUSE) && xw.pointerisvisible)
		wlsetpointer(POINTER_TEXT);
}
void clearurl(void);
