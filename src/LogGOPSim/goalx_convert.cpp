/*
 * goalx-convert: rewrites a legacy (4223) or GOALX 1.1 trace as GOALX 1.1.
 *
 * Every rank is decoded into the same in-memory graph txt2bin builds from GOAL
 * text (nodes in their original order, dependents in appendix order) and
 * written by the same serializer, after a first pass that collects the field
 * maxima. So the output equals what txt2bin writes from the equivalent text
 * with the same options, except for the metadata.
 *
 * --split-tag undoes a communicator packed into the tag: each send and recv gets
 * the plain tag back and the communicator in a field of its own (--comm-field).
 * The rule is recorded in the metadata (tag_split).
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

/* how a communicator was packed into the tag */
struct TagSplit {
	enum { NONE, BITS, DECIMAL } kind = NONE;
	uint32_t n = 0; // BITS: the tag's low bits; DECIMAL: the multiplier

	/* splits a packed tag into (tag, communicator) */
	void apply(uint64_t& tag, uint64_t& comm) const {
		if (tag == ANY) { // the packing kept no communicator (MPI_ANY_TAG): ANY communicator
			comm = ANY;
		} else if (kind == BITS) {
			comm = tag >> n;
			tag &= (uint64_t{1} << n) - 1;
		} else {
			comm = tag % n;
			tag /= n;
		}
	}

	static bool parse(const char* s, TagSplit* out) {
		char* end;
		if (strncmp(s, "bits:", 5) == 0) {
			out->kind = BITS;
			unsigned long v = strtoul(s + 5, &end, 10);
			out->n = (uint32_t) v;
			return *end == '\0' && end != s + 5 && v >= 1 && v <= 31;
		}
		if (strncmp(s, "decimal:", 8) == 0) {
			out->kind = DECIMAL;
			unsigned long v = strtoul(s + 8, &end, 10);
			out->n = (uint32_t) v;
			return *end == '\0' && end != s + 8 && v >= 2 && v <= 0xFFFFFFFFUL;
		}
		return false;
	}
};

static void remove_partial_output() {
	if (partial_output != NULL) unlink(partial_output);
}

/* rebuilds rank r of the input as a writer-side graph */
static void load_rank(SerializedGraph& in, const std::vector<int>& slot_of_custom, CustomNames& names,
                      const std::vector<std::string>& custom, const TagSplit& split, const char* comm_field,
                      Graph& g) {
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
			uint64_t tag = op.Tag, comm;
			split.apply(tag, comm);
			nd->Tag = (uint32_t) tag;
			nd->Custom.push_back(std::make_pair(names.get(comm_field), comm));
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
	if (args.split_tag_given && !TagSplit::parse(args.split_tag_arg, &split)) {
		fprintf(stderr, "Invalid --split-tag '%s', expected bits:N (1 <= N <= 31) or decimal:M (M >= 2)\n", args.split_tag_arg);
		exit(EXIT_FAILURE);
	}

	std::vector<Requirement> none;
	Parser in(args.input_arg, false, none, "interp", true);
	const std::vector<std::string>& custom = in.GetCustomSlots();
	std::vector<int> slot_of_custom;
	for (size_t c = 0; c < custom.size(); c++) slot_of_custom.push_back(in.GetCustomSlot(custom[c].c_str()));
	uint32_t num_ranks = in.schedules.size();
	for (size_t c = 0; c < custom.size(); c++) {
		if (split.kind != TagSplit::NONE && custom[c] == args.comm_field_arg) {
			fprintf(stderr, "Error: the input already has a '%s' field\n", args.comm_field_arg);
			exit(EXIT_FAILURE);
		}
	}

	// first pass: maxima
	FieldStats stats;
	CustomNames names;
	for (uint32_t r = 0; r < num_ranks; r++) {
		Graph g;
		load_rank(in.schedules[r], slot_of_custom, names, custom, split, args.comm_field_arg, g);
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
		schema.meta.push_back(std::make_pair(std::string("tag_split"),
		                                     std::string(args.split_tag_arg) + " -> tag, " + args.comm_field_arg));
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
		load_rank(in.schedules[r], slot_of_custom, names, custom, split, args.comm_field_arg, g);
		g.serialize_goalx(fd, r, num_ranks, stats.max_cpu, stats.max_nic, schema, names);
	}
	close(fd);
	partial_output = NULL;
	return 0;
}
