/* Arrow keys that another program makes of the D-pad are blocked, and no others. */
#include <assert.h>
#include <stdio.h>

#include "arrows.h"

int main(void)
{
	struct arrows a = {{0}, 0};
	double t = 1000;

	/* nothing held: everything passes */
	assert(!arrows_block(&a, 1, 1, 1, t) && !arrows_block(&a, 1, 0, 1, t));
	/* the D-pad goes down, and 8 ms later so does the key of the other program */
	arrows_pointing(&a, 2, t);
	assert(arrows_block(&a, 1, 1, 1, t + 0.008) == 2);
	assert(arrows_block(&a, 1, 1, 1, t + 0.02) == 1); /* repeated */
	assert(!arrows_block(&a, 0, 1, 1, t + 0.02));     /* another direction */
	assert(!arrows_block(&a, 1, 1, 0, t + 0.02));     /* a real keyboard */
	assert(!arrows_block(&a, 1, 0, 0, t + 0.02));
	assert(arrows_block(&a, 1, 0, 1, t + 5) == 1);    /* its release, however late */
	assert(!arrows_block(&a, 1, 0, 1, t + 5));
	/* long after the D-pad: somebody else wants that key */
	assert(!arrows_block(&a, 1, 1, 1, t + 5) && !arrows_block(&a, 1, 0, 1, t + 5.1));
	/* a key that got through is also let go, even if the D-pad is pressed meanwhile */
	assert(!arrows_block(&a, 3, 1, 1, t + 6));
	arrows_pointing(&a, 8, t + 6.1);
	assert(!arrows_block(&a, 3, 0, 1, t + 6.2));
	puts("only doubled arrow keys are blocked");
	return 0;
}
