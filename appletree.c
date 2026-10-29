// SPDX-License-Identifier: GPL-2.0-or-later
#include "dtc.h"
#include "srcpos.h"
#include <limits.h>

#define ADT_PROPERTY_NAME_SIZE 32
#define ADT_MAX_DEPTH 256

static void append_le32(struct data *data, uint32_t value)
{
	unsigned char bytes[] = { value, value >> 8, value >> 16, value >> 24 };
	*data = data_append_data(*data, bytes, sizeof(bytes));
}

static void append_property(struct data *output, const char *name,
			    struct data value)
{
	char key[ADT_PROPERTY_NAME_SIZE] = {0};
	struct marker *marker;
	unsigned int start;

	if (strlen(name) >= sizeof(key))
		die("ADT property name exceeds 31 bytes: %s\n", name);
	if (value.len > INT_MAX - 40U ||
	    output->len > INT_MAX - 40U - value.len)
		die("ADT property extent exceeds compiler limit\n");
	strcpy(key, name);
	*output = data_append_data(*output, key, sizeof(key));
	append_le32(output, value.len);
	start = output->len;
	*output = data_append_data(*output, value.len ? value.val : "", value.len);
	// Type markers retain cell widths through source merging and reference fixups.
	for (marker = value.markers; marker; marker = marker->next) {
		struct marker *next;
		unsigned int width, end, offset, byte;

		switch (marker->type) {
		case TYPE_UINT16: width = 2; break;
		case TYPE_UINT32: width = 4; break;
		case TYPE_UINT64: width = 8; break;
		default: continue;
		}
		for (next = marker->next; next; next = next->next)
			if (is_type_marker(next->type) || next->type == TYPE_NONE)
				break;
		end = next ? next->offset : value.len;
		if (end > value.len || marker->offset > end ||
		    (end - marker->offset) % width)
			die("Invalid typed ADT property: %s\n", name);
		for (offset = marker->offset; offset < end; offset += width)
			for (byte = 0; byte < width; byte++)
				output->val[start + offset + byte] =
					value.val[offset + width - byte - 1];
	}
	*output = data_append_align(*output, 4);
}

static void append_node(struct data *output, struct node *node, unsigned int depth)
{
	struct property *property, *name = get_property(node, "name");
	struct node *child;
	uint32_t properties = name ? 0 : 1, children = 0;

	if (depth >= ADT_MAX_DEPTH)
		die("ADT nesting exceeds %u levels\n", ADT_MAX_DEPTH);
	for_each_property(node, property)
		properties++;
	for_each_child(node, child)
		children++;
	if (output->len > INT_MAX - 8U)
		die("ADT node extent exceeds compiler limit\n");
	append_le32(output, properties);
	append_le32(output, children);
	if (name) {
		if (!data_is_one_string(name->val))
			die("ADT node name must be a single string\n");
		append_property(output, "name", name->val);
	} else {
		const char *node_name = node->parent ? node->name : "device-tree";
		struct data value = data_copy_mem(node_name, strlen(node_name) + 1);
		append_property(output, "name", value);
		data_free(value);
	}
	for_each_property(node, property)
		if (property != name)
			append_property(output, property->name, property->val);
	for_each_child(node, child)
		append_node(output, child, depth + 1);
}

void dt_to_adt(FILE *file, struct dt_info *dti)
{
	struct data output = empty_data;
	unsigned int padding = 0;

	if (dti->reservelist || reservenum || (dti->dtsflags & DTSF_PLUGIN))
		die("ADT has no reservation map or plugin overlay format\n");
	append_node(&output, dti->dt, 0);
	if (minsize > 0 && (unsigned int)minsize > output.len)
		padding = minsize - output.len;
	if (padsize > 0)
		padding = padsize;
	if (padding > INT_MAX - output.len)
		die("ADT padding exceeds compiler limit\n");
	output = data_append_zeroes(output, padding);
	if (alignsize && (unsigned int)alignsize - 1 > INT_MAX - output.len)
		die("ADT alignment exceeds compiler limit\n");
	if (alignsize)
		output = data_append_align(output, alignsize);
	if (fwrite(output.val, 1, output.len, file) != output.len)
		die("Error writing ADT: %s\n", strerror(errno));
	data_free(output);
}

static uint32_t take_le32(struct data *input, unsigned int *cursor)
{
	const unsigned char *bytes;

	if (*cursor > input->len || input->len - *cursor < 4)
		die("Truncated ADT integer\n");
	bytes = (unsigned char *)input->val + *cursor;
	*cursor += 4;
	return bytes[0] | (uint32_t)bytes[1] << 8 |
		(uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static struct node *read_node(struct data *input, unsigned int *cursor,
			     unsigned int depth)
{
	uint32_t properties, children, index;
	struct node *node = build_node(NULL, NULL, NULL);
	struct property *name;

	if (depth >= ADT_MAX_DEPTH)
		die("ADT nesting exceeds %u levels\n", ADT_MAX_DEPTH);
	properties = take_le32(input, cursor);
	children = take_le32(input, cursor);
	if (properties > (input->len - *cursor) / 36 ||
	    children > (input->len - *cursor) / 8)
		die("Invalid ADT node counts\n");
	for (index = 0; index < properties; index++) {
		char key[ADT_PROPERTY_NAME_SIZE];
		uint32_t size, padded;
		struct data value;

		if (input->len - *cursor < sizeof(key))
			die("Truncated ADT property name\n");
		memcpy(key, input->val + *cursor, sizeof(key));
		*cursor += sizeof(key);
		if (!memchr(key, 0, sizeof(key)) || !*key)
			die("Invalid ADT property name\n");
		size = take_le32(input, cursor);
		if (size > INT_MAX || size > input->len - *cursor)
			die("Invalid ADT property length\n");
		padded = ALIGN(size, 4);
		if (padded > input->len - *cursor)
			die("Truncated ADT property padding\n");
		if (get_property(node, key))
			die("Duplicate ADT property: %s\n", key);
		// ADT stores bytes without the source type metadata.
		value = data_add_marker(empty_data, TYPE_UINT8, NULL);
		value = data_append_data(value, input->val + *cursor, size);
		add_property(node, build_property(key, value, NULL));
		*cursor += padded;
	}
	name = get_property(node, "name");
	if (!name || !data_is_one_string(name->val))
		die("ADT node lacks a valid name property\n");
	name_node(node, depth ? name->val.val : "");
	for (index = 0; index < children; index++)
		add_child(node, read_node(input, cursor, depth + 1));
	return node;
}

struct dt_info *dt_from_adt(const char *fname)
{
	FILE *file = srcfile_relative_open(fname, NULL);
	struct data input = empty_data;
	char chunk[4096];
	size_t length;
	unsigned int cursor = 0;
	struct node *root;

	while ((length = fread(chunk, 1, sizeof(chunk), file))) {
		if (length > INT_MAX - input.len)
			die("ADT input exceeds compiler limit\n");
		input = data_append_data(input, chunk, length);
	}
	if (ferror(file))
		die("Error reading ADT: %s\n", strerror(errno));
	if (fclose(file))
		die("Error closing ADT input: %s\n", strerror(errno));
	root = read_node(&input, &cursor, 0);
	while (cursor < input.len)
		if (input.val[cursor++])
			die("Nonzero bytes after ADT root\n");
	data_free(input);
	return build_dt_info(DTSF_V1, NULL, root, 0);
}
