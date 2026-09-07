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

#include "fwts_acpi_object_eval.h"

/* Standard AML IDs for an ECAM-capable PCI host bridge. */
#define CID_PCI			"PNP0A03"
#define HID_ECAM		"PNP0A08"
#define HID_CPU			"ACPI0007"

static fwts_acpi_table_info *mtable;
static bool acpi_initialized;

static int method_brsi_init(fwts_framework *fw)
{
	if (fwts_acpi_init(fw) != FWTS_OK) {
		fwts_log_error(fw, "Cannot initialise ACPI.");
		return FWTS_ERROR;
	}
	acpi_initialized = true;

	return FWTS_OK;
}

static int method_brsi_deinit(fwts_framework *fw)
{
	if (acpi_initialized)
		return fwts_acpi_deinit(fw);
	return FWTS_OK;
}

typedef struct {
	fwts_framework *fw;
	char device_path[128];
	int io_num;
} method_brsi_aml010_rc;

typedef struct {
	fwts_framework *fw;
	unsigned int found;
	unsigned int walk_failed_counter;
	unsigned int has_io_counter;
} method_brsi_aml010_ctx;

static ACPI_STATUS method_brsi_aml010_crs_walk(ACPI_RESOURCE *resource, void *context)
{
	method_brsi_aml010_rc *rc = context;
	fwts_framework *fw = rc->fw;
	const char *desc = NULL;
	uint64_t min;
	uint64_t length;

	switch (resource->Type) {
	case ACPI_RESOURCE_TYPE_IO:
		desc = "IO";
		min = resource->Data.Io.Minimum;
		length = resource->Data.Io.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_FIXED_IO:
		desc = "FixedIO";
		min = resource->Data.FixedIo.Address;
		length = resource->Data.FixedIo.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_ADDRESS16:
		if (resource->Data.Address16.ResourceType == ACPI_IO_RANGE) {
			desc = "WordIO";
			min = resource->Data.Address16.Address.Minimum;
			length = resource->Data.Address16.Address.AddressLength;
		}
		break;
	case ACPI_RESOURCE_TYPE_ADDRESS32:
		if (resource->Data.Address32.ResourceType == ACPI_IO_RANGE) {
			desc = "DWordIO";
			min = resource->Data.Address32.Address.Minimum;
			length = resource->Data.Address32.Address.AddressLength;
		}
		break;
	case ACPI_RESOURCE_TYPE_ADDRESS64:
		if (resource->Data.Address64.ResourceType == ACPI_IO_RANGE) {
			desc = "QWordIO";
			min = resource->Data.Address64.Address.Minimum;
			length = resource->Data.Address64.Address.AddressLength;
		}
		break;
	case ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64:
		if (resource->Data.ExtAddress64.ResourceType == ACPI_IO_RANGE) {
			desc = "ExtendedIO";
			min = resource->Data.ExtAddress64.Address.Minimum;
			length = resource->Data.ExtAddress64.Address.AddressLength;
		}
		break;
	default:
		break;
	}

	if (desc) {
		rc->io_num++;
		fwts_log_info(fw,
			"PCIe Root Complex %s _CRS has I/O range descriptor %s "
			"(min=0x%" PRIx64 ", length=0x%" PRIx64 ").",
			rc->device_path[0] ? rc->device_path : "(unknown)",
			desc, min, length);
	}

	return AE_OK;
}

static void method_brsi_acpi_fullname(ACPI_HANDLE handle, char *out, size_t out_size)
{
	ACPI_BUFFER buf;

	if (!out || !out_size)
		return;

	buf.Pointer = out;
	buf.Length = out_size;
	out[0] = '\0';
	if (ACPI_FAILURE(AcpiGetName(handle, ACPI_FULL_PATHNAME, &buf)))
		strncpy(out, "(unknown)", out_size - 1);
}

static ACPI_STATUS method_brsi_aml010_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml010_ctx *ctx = context;
	fwts_framework *fw = ctx->fw;
	method_brsi_aml010_rc rc;
	ACPI_STATUS status;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	memset(&rc, 0, sizeof(rc));
	rc.fw = fw;
	method_brsi_acpi_fullname(handle, rc.device_path, sizeof(rc.device_path));

	fwts_log_info(fw,
		"Checking _CRS of PCIe Root Complex %s (HID %s / CID %s).",
		rc.device_path, HID_ECAM, CID_PCI);

	status = AcpiWalkResources(handle, METHOD_NAME__CRS,
		method_brsi_aml010_crs_walk, &rc);
	if (ACPI_FAILURE(status)) {
		ctx->walk_failed_counter++;
		fwts_log_error(fw,
			"Failed to walk _CRS of %s: %s.",
			rc.device_path, AcpiFormatException(status));
	}

	if (rc.io_num)
		ctx->has_io_counter++;
	ctx->found++;

	return AE_OK;
}

static int method_brsi_aml010(fwts_framework *fw)
{
	method_brsi_aml010_ctx ctx;
	ACPI_STATUS status;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	/*
	 * AcpiGetDevices() matches the given ID against both _HID and _CID,
	 * so PNP0A08 covers ECAM PCI Express host bridges.
	 * AE_NOT_FOUND means no matching device. Any other failure stops the
	 * check: partial visits are not reported as I/O findings or a pass.
	 */
	status = AcpiGetDevices(HID_ECAM, method_brsi_aml010_walk, &ctx, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_010: could not enumerate PCIe Root Complex devices "
			"with _HID/_CID %s (%s). The I/O range check was not "
			"completed.",
			HID_ECAM, AcpiFormatException(status));
		return FWTS_OK;
	}
	if (ctx.found == 0) {
		fwts_skipped(fw,
			"AML_010: no PCIe Root Complex with _HID/_CID %s found; "
			"skipping I/O range check.",
			HID_ECAM);
		return FWTS_OK;
	}
	if (ctx.has_io_counter > 0) {
		fwts_warning(fw,
			"AML_010: %u of %u PCIe Root Complex _CRS return I/O "
			"range descriptors. BRS-I says _CRS SHOULD NOT return "
			"I/O ranges (WordIO, DWordIO, QWordIO, IO, FixedIO or "
			"ExtendedIO).",
			ctx.has_io_counter, ctx.found);
		fwts_advice(fw,
			"Legacy PCI I/O BARs are uncommon on modern PCIe devices "
			"and describing I/O space can complicate Root Complex "
			"configuration. Remove I/O descriptors from the Root "
			"Complex _CRS unless a specific device requires them.");
	}
	if (ctx.walk_failed_counter > 0) {
		fwts_warning(fw,
			"AML_010: failed to inspect _CRS of %u of %u PCIe "
			"Root Complex device(s); not treated as "
			"\"does not return I/O range descriptors\".",
			ctx.walk_failed_counter, ctx.found);
	}
	if (ctx.has_io_counter == 0 && ctx.walk_failed_counter == 0) {
		fwts_passed(fw,
			"AML_010: _CRS of %u PCIe Root Complex device(s) "
			"does not return I/O range descriptors.",
			ctx.found);
	}

	return FWTS_OK;
}

static int method_brsi_aml020(fwts_framework *fw)
{
	unsigned int failed_count = 0;
	fwts_list_link *item;
	fwts_list *methods;
	bool found = false;

	if ((methods = fwts_acpi_object_get_names()) == NULL) {
		fwts_warning(fw,
			"AML_020: could not obtain the ACPI namespace name list. "
			"The _PRS/_SRS check was not completed.");
		return FWTS_OK;
	} else {
		fwts_list_foreach(item, methods) {
			char *name = fwts_list_data(char *, item);
			size_t len;
			ACPI_HANDLE handle;
			ACPI_OBJECT_TYPE type;
			ACPI_STATUS status;
			const char *which;

			if (name == NULL)
				continue;

			len = strlen(name);
			if (len < 5)
				continue;

			if (strncmp(name + len - 5, "._PRS", 5) == 0)
				which = "_PRS";
			else if (strncmp(name + len - 5, "._SRS", 5) == 0)
				which = "_SRS";
			else
				continue;

			status = AcpiGetHandle(NULL, name, &handle);
			if (ACPI_FAILURE(status)) {
				failed_count++;
				fwts_log_warning(fw, "AML_020: AcpiGetHandle(%s) failed: %s.",
					name, AcpiFormatException(status));
				continue;
			}

			status = AcpiGetType(handle, &type);
			if (ACPI_FAILURE(status)) {
				failed_count++;
				fwts_log_warning(fw, "AML_020: AcpiGetType(%s) failed: %s.",
					name, AcpiFormatException(status));
				continue;
			}

			/* Skip namespace scopes that happen to end in the same suffix. */
			if (type == ACPI_TYPE_LOCAL_SCOPE)
				continue;

			found = true;
			fwts_log_info(fw, "AML_020: found %s method %s.", which, name);
		}
	}

	if (found) {
		fwts_warning(fw,
			"AML_020: _PRS and/or _SRS methods are implemented. "
			"BRS-I says these methods SHOULD NOT be implemented.");
		fwts_advice(fw,
			"ACPI resource descriptors are typically used for "
			"devices with fixed resource ranges. Flexible resource "
			"assignment via _PRS/_SRS is not supported by most "
			"modern ACPI operating systems. Remove these methods "
			"unless a device truly requires runtime rebalancing. "
			"Note that PCI Interrupt Link devices (PNP0C0F) require "
			"_PRS/_SRS by definition; the usual fix is to use static "
			"GSIs in the _PRT.");
	} else if (failed_count) {
		fwts_warning(fw,
			"AML_020: AcpiGetHandle or AcpiGetType failed for %u "
			"name(s) ending in _PRS/_SRS; not treated as "
			"\"no methods are implemented\".",
			failed_count);
	} else {
		fwts_passed(fw,
			"AML_020: no _PRS or _SRS methods are implemented.");
	}

	return FWTS_OK;
}

typedef struct {
	uint32_t uid;
	int rintc_count;
	int under_sb;
	int under_pr;
	int under_elsewhere;
} method_brsi_aml030_hart;

typedef struct {
	fwts_framework *fw;
	fwts_list harts;
	int uid_missing;
	int uid_not_integer;
	int uid_too_large;
} method_brsi_aml030_ctx;

static method_brsi_aml030_hart *
method_brsi_aml030_hart_add_unique(method_brsi_aml030_ctx *ctx, uint32_t uid)
{
	method_brsi_aml030_hart *hart;
	fwts_list_link *item;
	fwts_list_foreach(item, &ctx->harts) {
		hart = (method_brsi_aml030_hart *)item->data;
		if (hart->uid == uid)
			return hart;
	}

	hart = calloc(1, sizeof(*hart));
	if (hart == NULL || fwts_list_append(&ctx->harts, hart) == NULL) {
		if (hart)
			free(hart);
		return NULL;
	}

	hart->uid = uid;
	return hart;
}

static int method_brsi_aml030_collect_uids(fwts_framework *fw, method_brsi_aml030_ctx *ctx)
{
	uint8_t *data;
	ssize_t length;
	method_brsi_aml030_hart *hart;
	fwts_acpi_madt_rintc *rintc;

	data = mtable->data;
	length = mtable->length;
	if (length < (ssize_t)sizeof(fwts_acpi_table_madt)) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_SIZE",
			"MADT is truncated.");
		return FWTS_ERROR;
	}

	data += sizeof(fwts_acpi_table_madt);
	length -= sizeof(fwts_acpi_table_madt);

	while (length > (ssize_t)sizeof(fwts_acpi_madt_sub_table_header)) {
		fwts_acpi_madt_sub_table_header *hdr =
			(fwts_acpi_madt_sub_table_header *)data;
		ssize_t body;

		if (hdr->length < sizeof(*hdr) || hdr->length > length) {
			fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_SUB_LEN",
				"The MADT subtable header Length is incorrect.");
			return FWTS_ERROR;
		}

		data += sizeof(*hdr);
		length -= sizeof(*hdr);
		body = hdr->length - sizeof(*hdr);

		if (hdr->type == FWTS_MADT_RINTC) {
			if (body < (ssize_t) sizeof(fwts_acpi_madt_rintc)) {
				fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_RINTC",
					"The MADT RINTC subtable header Length is too small.");
				return FWTS_ERROR;
			}
			rintc = (fwts_acpi_madt_rintc* )data;
			if (rintc->flags & (ACPI_MADT_ENABLED | ACPI_MADT_ONLINE_CAPABLE)) {
				hart = method_brsi_aml030_hart_add_unique(ctx, rintc->uid);
				if (!hart) {
					fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_ALLOC",
						"Failed to allocate a per-hart record.");
					return FWTS_OUT_OF_MEMORY;
				}
				hart->rintc_count++;
			}
		}
		data += body;
		length -= body;
	}

	if (length) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_TRAILING",
			"MADT has %zd trailing bytes.",
			length);
		return FWTS_ERROR;
	}

	return FWTS_OK;
}

static ACPI_STATUS method_brsi_eval_uid(ACPI_HANDLE handle, uint64_t *out)
{
	ACPI_BUFFER buf = { ACPI_ALLOCATE_BUFFER, NULL };
	ACPI_STATUS status;
	ACPI_OBJECT *obj;


	status = AcpiEvaluateObject(handle, "_UID", NULL, &buf);
	if (ACPI_FAILURE(status))
		return status;

	status = AE_TYPE;
	if (!buf.Pointer)
		return status;

	obj = buf.Pointer;
	if (obj->Type == ACPI_TYPE_INTEGER) {
		status = AE_OK;
		if (out)
			*out = obj->Integer.Value;
	}

	free(buf.Pointer);
	return status;
}

static ACPI_STATUS method_brsi_aml030_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml030_ctx *ctx = context;
	method_brsi_aml030_hart *hart;
	ACPI_STATUS status;
	char path[128];
	uint64_t uid;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	method_brsi_acpi_fullname(handle, path, sizeof(path));
	fwts_log_info(ctx->fw, "AML_030: found %s at %s.", HID_CPU, path);


	status = method_brsi_eval_uid(handle, &uid);
	if (status == AE_NOT_FOUND) {
		fwts_log_error(ctx->fw,
			"AML_030: per-hart object at %s has no _UID.",
			path);
		ctx->uid_missing++;
		return AE_OK;
	} else if (status == AE_TYPE) {
		fwts_log_error(ctx->fw,
			"AML_030: _UID of per-hart object at %s is not an Integer.",
			path);
		ctx->uid_not_integer++;
		return AE_OK;
	} else if (ACPI_FAILURE(status)) {
		fwts_log_error(ctx->fw,
			"AML_030: failed to evaluate _UID for per-hart object at %s.",
			path);
		return status;
	}

	if (uid > UINT32_MAX) {
		fwts_log_error(ctx->fw,
			"AML_030: _UID 0x%" PRIx64 " of per-hart object at %s exceeds 32 bits.",
			uid, path);
		ctx->uid_too_large++;
		return AE_OK;
	}

	hart = method_brsi_aml030_hart_add_unique(ctx, uid);
	if (!hart) {
		fwts_log_error(ctx->fw,
			"AML_030: failed to allocate a per-hart record for %s.",
			path);
		return AE_NO_MEMORY;
	}

	if (strncmp(path, "\\_SB_.", 6) == 0)
		hart->under_sb++;
	else if (strncmp(path, "\\_PR_.", 6) == 0)
		hart->under_pr++;
	else
		hart->under_elsewhere++;

	return AE_OK;
}

static int method_brsi_aml030(fwts_framework *fw)
{
	method_brsi_aml030_ctx ctx;
	method_brsi_aml030_hart *hart;
	fwts_list_link *item;
	ACPI_STATUS status;
	int under_elsewhere = 0;
	int under_pr = 0;
	int under_sb = 0;
	int rintc_count = 0;
	int multi_rintc = 0;
	int multi_aml = 0;
	int no_rintc = 0;
	int no_aml = 0;
	int ns;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	if (fwts_acpi_find_table(fw, "APIC", 0, &mtable) != FWTS_OK) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_FIND",
			"Cannot find ACPI MADT tables.");
		return FWTS_OK;
	}

	if (!mtable || mtable->length == 0) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_NO_MADT",
			"Required ACPI MADT (APIC) table not found");
		return FWTS_OK;
	}

	fwts_list_init(&ctx.harts);
	if (method_brsi_aml030_collect_uids(fw, &ctx) != FWTS_OK) {
		fwts_list_free_items(&ctx.harts, free);
		return FWTS_OK;
	}

	status = AcpiGetDevices(HID_CPU, method_brsi_aml030_walk, &ctx, NULL);
	if (ACPI_SUCCESS(status) || status == AE_NOT_FOUND)
		status = AcpiWalkNamespace(ACPI_TYPE_PROCESSOR, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX,
			method_brsi_aml030_walk, NULL, &ctx, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_030: could not enumerate per-hart " HID_CPU
			" or Processor() objects (%s). "
			"The per-hart check was not completed.",
			AcpiFormatException(status));
		fwts_list_free_items(&ctx.harts, free);
		return FWTS_OK;
	}
	if (ctx.uid_missing || ctx.uid_not_integer || ctx.uid_too_large) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_UID",
			"Per-hart " HID_CPU " and Processor() objects must "
			"return an Integer _UID that fits in the 32-bit MADT "
			"RINTC UID (%d with no _UID, %d whose _UID is not an "
			"Integer, %d whose _UID exceeds 32 bits).",
			ctx.uid_missing, ctx.uid_not_integer, ctx.uid_too_large);
		fwts_list_free_items(&ctx.harts, free);
		return FWTS_OK;
	}

	fwts_list_foreach(item, &ctx.harts) {
		hart = (method_brsi_aml030_hart *)(item->data);
		ns = hart->under_sb + hart->under_pr + hart->under_elsewhere;
		under_sb += hart->under_sb;
		under_pr += hart->under_pr;
		under_elsewhere += hart->under_elsewhere;

		no_rintc += hart->rintc_count == 0 ? 1 : 0;
		multi_rintc += hart->rintc_count > 1 ? 1 : 0;
		no_aml += ns == 0 ? 1 : 0;
		multi_aml += ns > 1 ? 1 : 0;

		rintc_count++;
	}

	if (no_rintc || no_aml || multi_rintc || multi_aml) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_MATCH",
			"Per-hart objects are not a one-to-one match with "
			"applicable MADT RINTC entries (Enabled or Online "
			"Capable): %d with no RINTC, %d RINTC entr%s with no "
			"AML object, %d UID%s with more than one RINTC, "
			"%d UID%s with more than one AML object.",
			no_rintc, no_aml, no_aml == 1 ? "y" : "ies",
			multi_rintc, multi_rintc == 1 ? "" : "s",
			multi_aml, multi_aml == 1 ? "" : "s");
	} else if (under_pr || under_elsewhere) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_SB",
			"Per-hart %s objects must be under \\_SB, "
			"not deprecated \\_PR (%d under \\_PR, %d elsewhere, "
			"%d under \\_SB).",
			HID_CPU, under_pr, under_elsewhere, under_sb);
	} else if (rintc_count == 0) {
		fwts_skipped(fw,
			"AML_030: no applicable MADT RINTC entries and no %s "
			"per-hart objects were found.",
			HID_CPU);
	} else {
		fwts_passed(fw,
			"AML_030: %d %s per-hart object(s) under \\_SB match "
			"%d applicable MADT RINTC entr%s one-to-one.",
			under_sb, HID_CPU, rintc_count,
			rintc_count == 1 ? "y" : "ies");
	}

	fwts_list_free_items(&ctx.harts, free);
	return FWTS_OK;
}

static fwts_framework_minor_test method_brsi_tests[] = {
	{ method_brsi_aml010,
	  "AML_010: PCIe Root Complex _CRS SHOULD NOT return I/O ranges." },
	{ method_brsi_aml020,
	  "AML_020: _PRS and _SRS methods SHOULD NOT be implemented." },
	{ method_brsi_aml030,
	  "AML_030: per-hart devices MUST be under \\_SB, not \\_PR." },
	{ NULL, NULL }
};

static fwts_framework_ops method_brsi_ops = {
	.description = "RISC-V BRS-I ACPI Methods and Objects test.",
	.init        = method_brsi_init,
	.deinit      = method_brsi_deinit,
	.minor_tests = method_brsi_tests
};

FWTS_REGISTER("method_brsi", &method_brsi_ops, FWTS_TEST_ANYTIME, FWTS_FLAG_BRSI)

#endif
