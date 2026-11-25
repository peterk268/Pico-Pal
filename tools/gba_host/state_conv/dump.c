/* the host's gba_t layout table (layout.c) to stdout, for convert.py */
#include <stdint.h>
#include <stdio.h>

extern const uint32_t gba_t_layout[][3];

int main(void) {
	for (int i = 0;; ++i) {
		fwrite(gba_t_layout[i], sizeof(uint32_t), 3, stdout);
		if (!gba_t_layout[i][1]) break;   /* the terminator: { sizeof(gba_t), 0, 0 } */
	}
	return 0;
}
