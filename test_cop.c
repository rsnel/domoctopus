/* test_cop.c - cop_5mxm90n() against the reference values of the Python
 * model (test_cop.ref: n t_out load ftxp25 cop heat elec)
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#include <stdio.h>
#include <math.h>
#include "cop.h"

int main(int argc, char *argv[]) {
	FILE *f = fopen(argc > 1 ? argv[1] : "test_cop.ref", "r");
	int n, f25, checks = 0, failures = 0;
	double t, load, cop, heat, elec;

	if (!f) {
		perror("test_cop.ref");
		return 1;
	}

	while (fscanf(f, "%d %lf %lf %d %lf %lf %lf", &n, &t, &load, &f25, &cop, &heat, &elec) == 7) {
		double h, e, c = cop_5mxm90n(n, t, load, f25, &h, &e);
		checks++;
		if (fabs(c - cop) > 1e-9 || fabs(h - heat) > 1e-9 || fabs(e - elec) > 1e-9) {
			if (failures++ < 10) printf("FAIL n=%d t=%g load=%g ftxp25=%d: %.9f %.9f %.9f, expected %.9f %.9f %.9f\n",
					n, t, load, f25, c, h, e, cop, heat, elec);
		}
	}
	fclose(f);

	printf("%d checks, %d failures\n", checks, failures);
	return !!failures;
}
