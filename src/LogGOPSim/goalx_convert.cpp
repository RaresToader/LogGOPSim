/*
 * goalx-convert: rewrites a legacy (4223) or GOALX 1.1 trace as GOALX 1.1.
 *
 * Every rank is decoded into the same in-memory graph txt2bin builds from GOAL
 * text (nodes in their original order, dependents in appendix order) and
 * written by the same serializer, after a first pass that collects the field
 * maxima. So the output equals what txt2bin writes from the equivalent text
 * with the same options, except for the metadata.
 *
 * --split-tag undoes fields packed into the tag: each send and recv gets the
 * plain tag back and every packed value in a field of its own. bits:N and
 * decimal:M unpack a communicator (into --comm-field); digits:... unpack decimal
 * digit groups, e.g. ATLAHS NCCL tags (nccl). The rule is recorded in the
 * metadata (tag_split).
 */
#include <map>
#include <string>
#include <vector>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "Parser.hpp"
#include "goalx_convert_cmdline.h"

static const char* partial_output = NULL;

static const uint64_t ANY = 0xFFFFFFFFULL; // ANY_SOURCE, ANY_TAG and ANY communicator

/* ATLAHS NCCL tags: count, channel (2 digits), seq (4), type (1), comm_index (2), in decimal */
static const char* const NCCL_RULE = "digits:channel=2,seq=4,msg_type=1,comm_id=2";

/* how values were packed into the tag */
struct TagSplit {
	enum { NONE, BITS, DECIMAL, DIGITS } kind = NONE;
	uint32_t n = 0;                  // BITS: the tag's low bits; DECIMAL: the multiplier
	std::vector<std::string> names;  // the fields, in the order they appear in the tag
	std::vector<uint32_t> digits;    // DIGITS: the decimal digits of each field

	/* splits a packed tag into the plain tag (what is left in front) and one value per field */
	void apply(uint64_t& tag, std::vector<uint64_t>& values) const {
		values.assign(names.size(), 0);
		if (tag == ANY) { // the packing kept no values (MPI_ANY_TAG): ANY in every field
			values.assign(names.size(), ANY);
		} else if (kind == BITS) {
			values[0] = tag >> n;
			tag &= (uint64_t{1} << n) - 1;
		} else if (kind == DECIMAL) {
			values[0] = tag % n;
			tag /= n;
		} else {
			for (size_t i = names.size(); i-- > 0;) { // the last field holds the lowest digits
				uint64_t p = 1;
				for (uint32_t d = 0; d < digits[i]; d++) p *= 10;
				values[i] = tag % p;
				tag /= p;
			}
		}
	}

	static bool parse(const char* s, const char* comm_field, TagSplit* out) {
		char* end;
		if (strcmp(s, "nccl") == 0) s = NCCL_RULE;
		if (strncmp(s, "bits:", 5) == 0) {
			out->kind = BITS;
			out->names.assign(1, comm_field);
			unsigned long v = strtoul(s + 5, &end, 10);
			out->n = (uint32_t) v;
			return *end == '\0' && end != s + 5 && v >= 1 && v <= 31;
		}
		if (strncmp(s, "decimal:", 8) == 0) {
			out->kind = DECIMAL;
			out->names.assign(1, comm_field);
			unsigned long v = strtoul(s + 8, &end, 10);
			out->n = (uint32_t) v;
			return *end == '\0' && end != s + 8 && v >= 2 && v <= 0xFFFFFFFFUL;
		}
		if (strncmp(s, "digits:", 7) == 0) { // name=digits,...
			out->kind = DIGITS;
			std::string spec = s + 7;
			uint32_t total = 0;
			size_t pos = 0;
			while (pos <= spec.size()) {
				size_t comma = spec.find(',', pos);
				std::string item = spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
				size_t eq = item.find('=');
				if (eq == std::string::npos || eq == 0) return false;
				unsigned long d = strtoul(item.c_str() + eq + 1, &end, 10);
				if (*end != '\0' || end == item.c_str() + eq + 1 || d < 1 || d > 9) return false;
				out->names.push_back(item.substr(0, eq));
				out->digits.push_back((uint32_t) d);
				total += (uint32_t) d;
				if (comma == std::string::npos) break;
				pos = comma + 1;
			}
			return !out->names.empty() && total <= 18; // the fields fit a 64-bit tag
		}
		return false;
	}
};

static void remove_partial_output() {
	if (partial_output != NULL) unlink(partial_output);
}

/* rebuilds rank r of the input as a writer-side graph */
static void load_rank(SerializedGraph& in, const std::vector<int>& slot_of_custom, CustomNames& names,
                      const std::vector<std::string>& custom, const TagSplit& split, Graph& g) {
	std::vector<uint64_t> values;
	uint32_t n = in.GetNumNodes();
	std::vector<Node*> nodes(n);
	std::vector<DeserializedNode> in_nodes(n);
	for (uint32_t i = 0; i < n; i++) {
		const DeserializedNode& op = in_nodes[i] = in.GetNode(i);
		Node* nd = g.addNode();
		nd->Type = op.Type;
		nd->Peer = op.Peer;
		nd->Size = op.Size;
		nd->Tag = op.Tag;
		nd->Proc = op.Proc;
		nd->Nic = op.Nic;
		for (size_t c = 0; c < custom.size(); c++) {
			nd->Custom.push_back(std::make_pair(names.get(custom[c]), in.GetCustom(i, (uint16_t) slot_of_custom[c])));
		}
		if (split.kind != TagSplit::NONE && (op.Type == OPTYPE_SEND || op.Type == OPTYPE_RECV)) {
			uint64_t tag = op.Tag;
			split.apply(tag, values);
			nd->Tag = (uint32_t) tag;
			for (size_t f = 0; f < split.names.size(); f++)
				nd->Custom.push_back(std::make_pair(names.get(split.names[f]), values[f]));
		}
		nodes[i] = nd;
	}
	for (uint32_t i = 0; i < n; i++) {
		const std::vector<uint32_t>& done = in_nodes[i].DependOnMe;
		for (size_t k = 0; k < done.size(); k++) g.addDependency(nodes[done[k]], nodes[i]);
		const std::vector<uint32_t>& start = in_nodes[i].StartDependOnMe;
		for (size_t k = 0; k < start.size(); k++) g.addStartDependency(nodes[start[k]], nodes[i]);
	}
	for (uint32_t i = 0; i < n; i++) {
		if (nodes[i]->DependenciesCnt != in_nodes[i].DependenciesCnt) {
			fprintf(stderr, "Error: rank node %u: depcnt %u does not match its %u incoming edges\n",
			        i, in_nodes[i].DependenciesCnt, nodes[i]->DependenciesCnt);
			exit(EXIT_FAILURE);
		}
	}
}

int main(int argc, char** argv) {
	gengetopt_args_info args;
	if (cmdline_parser(argc, argv, &args) != 0) exit(EXIT_FAILURE);
	atexit(remove_partial_output);

	std::string err;
	SchemaSpec spec;
	if (!Schema::parse_spec(args.schema_arg, &spec, &err)) {
		fprintf(stderr, "Invalid --schema: %s\n", err.c_str());
		exit(EXIT_FAILURE);
	}

	// the second pass re-reads the mapped input while writing: never write onto it
	struct stat si, so;
	if (stat(args.input_arg, &si) == 0 && stat(args.output_arg, &so) == 0 && si.st_dev == so.st_dev && si.st_ino == so.st_ino) {
		fprintf(stderr, "Error: input and output are the same file (%s); write to a new file\n", args.output_arg);
		exit(EXIT_FAILURE);
	}

	TagSplit split;
	if (args.split_tag_given && !TagSplit::parse(args.split_tag_arg, args.comm_field_arg, &split)) {
		fprintf(stderr, "Invalid --split-tag '%s', expected bits:N (1 <= N <= 31), decimal:M (M >= 2), "
		                "digits:name=digits,... (1 to 9 digits each, 18 in all) or nccl\n", args.split_tag_arg);
		exit(EXIT_FAILURE);
	}

	std::vector<Requirement> none;
	Parser in(args.input_arg, false, none, "interp", true);
	const std::vector<std::string>& custom = in.GetCustomSlots();
	std::vector<int> slot_of_custom;
	for (size_t c = 0; c < custom.size(); c++) slot_of_custom.push_back(in.GetCustomSlot(custom[c].c_str()));
	uint32_t num_ranks = in.schedules.size();
	for (size_t c = 0; c < custom.size(); c++) {
		for (size_t f = 0; f < split.names.size(); f++) {
			if (custom[c] == split.names[f]) {
				fprintf(stderr, "Error: the input already has a '%s' field\n", custom[c].c_str());
				exit(EXIT_FAILURE);
			}
		}
	}

	// first pass: maxima
	FieldStats stats;
	CustomNames names;
	for (uint32_t r = 0; r < num_ranks; r++) {
		Graph g;
		load_rank(in.schedules[r], slot_of_custom, names, custom, split, g);
		g.collect_stats(stats, names, num_ranks);
	}

	Schema schema;
	Layout layout = strcmp(args.layout_arg, "aligned") == 0 ? LAYOUT_ALIGNED : LAYOUT_PACKED;
	if (!Schema::build(spec, stats, layout, &schema, &err)) {
		fprintf(stderr, "Error: %s\n", err.c_str());
		exit(EXIT_FAILURE);
	}
	struct stat st;
	stat(args.input_arg, &st);
	std::string in_path = args.input_arg;
	schema.meta.push_back(std::make_pair(std::string("producer"), std::string("goalx-convert")));
	schema.meta.push_back(std::make_pair(std::string("converted_from"), std::string(basename(&in_path[0]))));
	schema.meta.push_back(std::make_pair(std::string("source_bytes"), std::to_string((unsigned long long) st.st_size)));
	if (split.kind != TagSplit::NONE) {
		std::string fields = "tag";
		for (size_t f = 0; f < split.names.size(); f++) fields += ", " + split.names[f];
		std::string rule = strcmp(args.split_tag_arg, "nccl") == 0 ? NCCL_RULE : args.split_tag_arg;
		schema.meta.push_back(std::make_pair(std::string("tag_split"), rule + " -> " + fields));
	}
	for (unsigned int i = 0; i < args.meta_given; i++) {
		std::string kv = args.meta_arg[i];
		size_t eq = kv.find('=');
		if (eq == std::string::npos || eq == 0) {
			fprintf(stderr, "Invalid --meta '%s', expected key=value\n", kv.c_str());
			exit(EXIT_FAILURE);
		}
		schema.meta.push_back(std::make_pair(kv.substr(0, eq), kv.substr(eq + 1)));
	}

	// second pass: write
	partial_output = args.output_arg;
	int fd = open(args.output_arg, O_RDWR | O_CREAT | O_TRUNC, S_IWUSR | S_IRUSR | S_IRGRP | S_IROTH);
	if (fd == -1) {
		perror(args.output_arg);
		exit(EXIT_FAILURE);
	}
	for (uint32_t r = 0; r < num_ranks; r++) {
		Graph g;
		load_rank(in.schedules[r], slot_of_custom, names, custom, split, g);
		g.serialize_goalx(fd, r, num_ranks, stats.max_cpu, stats.max_nic, schema, names);
	}
	close(fd);
	partial_output = NULL;
	return 0;
}
