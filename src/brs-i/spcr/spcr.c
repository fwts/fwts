/*
 * Copyright (C) 2026 Xiang W <wangxiang@iscas.ac.cn>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <https://www.gnu.org/licenses/>.
 *
 */
#include "fwts.h"

#if defined(FWTS_HAS_ACPI) && defined(FWTS_ARCH_RISCV)

static fwts_acpi_table_info *table;
static bool exist_gop;

static int spcr_brsi_init(fwts_framework *fw)
{
	int rc;

	rc = fwts_acpi_find_table(fw, "SPCR", 0, &table);
	if (rc != FWTS_OK) {
		fwts_log_error(fw, "Cannot read ACPI tables.");
		return FWTS_ERROR;
	}

	return rc;
}

static int spcr_brsi_deinit(fwts_framework *fw)
{
	FWTS_UNUSED(fw);

	return FWTS_OK;
}


static int spcr_brsi_test1(fwts_framework *fw)
{
	bool have_spcr = (table != NULL && table->length > 0);

	if (have_spcr) {
		fwts_passed(fw,
			"The Serial Port Console Redirection Table (SPCR) is present "
			"on this RISC-V BRS system.");
	} else if (exist_gop) {
		fwts_passed(fw,
			"SPCR is not present, but --brs-i-gop was specified; "
			"ACPI_050 does not require SPCR in this case.");
	} else {
		fwts_warning(fw,
			"No SPCR table found and no evidence of GOP was detected. "
			"This does not prove GOP was unavailable. "
			"If graphics were not exposed via EFI_GRAPHICS_OUTPUT_PROTOCOL, "
			"this is a BRS violation. Re-run with --brs-i-gop if GOP was present.");
	}

	return FWTS_OK;
}

static int options_handler(
	fwts_framework *fw,
	int argc,
	char * const argv[],
	int option_char,
	int long_index)
{
	FWTS_UNUSED(fw);
	FWTS_UNUSED(argc);
	FWTS_UNUSED(argv);

	if (option_char == 0) {
		switch (long_index) {
		case 0:	/* --brs-i-gop */
			exist_gop = true;
			break;
		}
	}
	return FWTS_OK;
}

static fwts_option options[] = {
	{ "brs-i-gop", "", 0,
	  "Platform has implemented GOP (Graphics Output Protocol)" },
	{NULL, NULL, 0, NULL}
};

static fwts_framework_minor_test spcr_brsi_tests[] = {
	{ spcr_brsi_test1, "Check SPCR table presence when GOP is unavailable." },
	{ NULL, NULL }
};

static fwts_framework_ops spcr_brsi_ops = {
	.description     = "RISC-V BRS-I SPCR Serial Port Console Redirection Table test.",
	.init            = spcr_brsi_init,
	.deinit          = spcr_brsi_deinit,
	.minor_tests     = spcr_brsi_tests,
	.options         = options,
	.options_handler = options_handler
};

FWTS_REGISTER("spcr_brsi", &spcr_brsi_ops, FWTS_TEST_ANYTIME, FWTS_FLAG_BRSI)

#endif
