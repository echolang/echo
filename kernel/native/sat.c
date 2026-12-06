#include <lean/lean.h>

/*
CaDiCaL in process, through the C API of the libcadical.a the Lean toolchain ships. untrusted like the
rest of the builder: the checker bit-blasts the formula again and checks the LRAT proof against that.
the toolchain ships no header for it, and its C compiler none for libc, so both are declared here
*/

typedef struct echo_file echo_file;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wbuiltin-requires-header"
echo_file *fopen(const char *path, const char *mode);
int fclose(echo_file *file);
#pragma clang diagnostic pop

typedef struct CCaDiCaL CCaDiCaL;

CCaDiCaL *ccadical_init(void);
void ccadical_release(CCaDiCaL *solver);
void ccadical_set_option(CCaDiCaL *solver, const char *name, int value);
void ccadical_limit(CCaDiCaL *solver, const char *name, int limit);
void ccadical_trace_proof(CCaDiCaL *solver, echo_file *file, const char *name);
void ccadical_close_proof(CCaDiCaL *solver);
void ccadical_add(CCaDiCaL *solver, int literal);
int ccadical_solve(CCaDiCaL *solver);

// `clauses` is little-endian int32 literals, a 0 ending each clause, in DIMACS order: LRAT numbers the
// input clauses by position. true when the solver refuted them within `conflicts`, the proof then in
// `proof_path`
LEAN_EXPORT lean_obj_res echo_sat_lrat(b_lean_obj_arg clauses, b_lean_obj_arg proof_path, uint32_t conflicts, lean_obj_arg world)
{
    (void)world;

    const char *path = lean_string_cstr(proof_path);

    // binary, so a proof line ends in a newline alone on every platform
    echo_file *proof = fopen(path, "wb");

    if (proof == NULL) {
        return lean_io_result_mk_ok(lean_box(0));
    }

    CCaDiCaL *solver = ccadical_init();

    // options before the first clause: the solver accepts them only while it is still being configured
    ccadical_set_option(solver, "quiet", 1);
    ccadical_set_option(solver, "lrat", 1);
    ccadical_set_option(solver, "binary", 0);
    ccadical_limit(solver, "conflicts", (int)conflicts);
    ccadical_trace_proof(solver, proof, path);

    const uint8_t *bytes = lean_sarray_cptr(clauses);
    const size_t count = lean_sarray_size(clauses) / 4;

    for (size_t i = 0; i < count; i++) {
        const uint8_t *at = bytes + i * 4;
        const uint32_t literal = (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
        ccadical_add(solver, (int32_t)literal);
    }

    const int answer = ccadical_solve(solver);

    ccadical_close_proof(solver);
    ccadical_release(solver);
    fclose(proof);

    return lean_io_result_mk_ok(lean_box(answer == 20));
}
