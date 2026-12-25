#include <lean/lean.h>

/*
CaDiCaL in process, through the C API of the libcadical.a the Lean toolchain ships. untrusted like the
rest of the builder: the checker bit-blasts the formula again and checks the LRAT proof against that.
the toolchain ships no header for it, and its C compiler none for libc, so both are declared here
*/

typedef struct echo_file echo_file;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wbuiltin-requires-header"
echo_file *tmpfile(void);
int fclose(echo_file *file);
int fflush(echo_file *file);
int fseek(echo_file *file, long offset, int whence);
long ftell(echo_file *file);
size_t fread(void *into, size_t size, size_t count, echo_file *file);
void *malloc(size_t size);
void *calloc(size_t count, size_t size);
void *realloc(void *old, size_t size);
void free(void *old);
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
int ccadical_val(CCaDiCaL *solver, int literal);
void ccadical_set_terminate(CCaDiCaL *solver, void *state, int (*terminate)(void *state));
void ccadical_set_learn(CCaDiCaL *solver, void *state, int max_length, void (*learn)(void *state, int *clause));

// the step count's epoch: it moves when a search is done or abandoned, and a solve started under an
// older one stops
static uint64_t echo_sat_epoch_now = 0;

LEAN_EXPORT lean_obj_res echo_sat_set_epoch(uint64_t epoch, lean_obj_arg world)
{
    (void)world;
    __atomic_store_n(&echo_sat_epoch_now, epoch, __ATOMIC_RELAXED);
    return lean_io_result_mk_ok(lean_box(0));
}

static int echo_sat_cancelled(void *state)
{
    return __atomic_load_n(&echo_sat_epoch_now, __ATOMIC_RELAXED) != *(const uint64_t *)state;
}

// one clause learned, one conflict: what a solve did, counted the same on every machine
static void echo_sat_learned(void *state, int *clause)
{
    (void)clause;
    (*(uint64_t *)state)++;
}

// a proof the solver wrote in the binary form, read a number at a time
typedef struct
{
    const uint8_t *at;
    const uint8_t *end;
} echo_reader;

static uint64_t echo_read_number(echo_reader *in)
{
    uint64_t value = 0;

    for (unsigned shift = 0; in->at < in->end && shift < 64; shift += 7) {
        const uint8_t byte = *in->at++;
        value |= (uint64_t)(byte & 127) << shift;

        if ((byte & 128) == 0) {
            break;
        }
    }

    return value;
}

// text that grows as it is written, one byte always left for the end
typedef struct
{
    char *text;
    size_t size;
    size_t room;
} echo_text;

static void echo_write_number(echo_text *out, uint64_t value, int negative, char after)
{
    if (out->size + 24 > out->room) {
        const size_t room = out->room * 2;
        char *text = realloc(out->text, room);

        if (text == NULL) {
            return;
        }

        out->text = text;
        out->room = room;
    }

    char digits[20];
    unsigned count = 0;

    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0);

    if (negative) {
        out->text[out->size++] = '-';
    }

    while (count > 0) {
        out->text[out->size++] = digits[--count];
    }

    out->text[out->size++] = after;
}

// the steps of `proof` the empty clause rests on, as LRAT text numbered without a gap after the `inputs`
// input clauses, as its reader counts them. what the solver learned on the way and never used is most
// of a proof, and every reader of a certificate pays for it. NULL for one with a step by resolution on
// a pivot, or one that does not end
static char *echo_trimmed(const uint8_t *proof, size_t size, uint64_t inputs)
{
    size_t steps = 0;
    size_t room = 1024;
    const uint8_t **starts = malloc(room * sizeof *starts);
    uint64_t *ids = malloc(room * sizeof *ids);
    echo_reader in = { proof, proof + size };
    uint64_t last = inputs;
    int ended = 0;
    int plain = starts != NULL && ids != NULL;

    while (plain && !ended && in.at < in.end) {
        const uint8_t kind = *in.at++;

        if (kind == 'd') {
            while (echo_read_number(&in) != 0) {
            }

            continue;
        }

        if (kind != 'a') {
            plain = 0;
            break;
        }

        if (steps == room) {
            room *= 2;
            const uint8_t **more_starts = realloc(starts, room * sizeof *starts);
            starts = more_starts != NULL ? more_starts : starts;
            uint64_t *more_ids = realloc(ids, room * sizeof *ids);
            ids = more_ids != NULL ? more_ids : ids;

            if (more_starts == NULL || more_ids == NULL) {
                plain = 0;
                break;
            }
        }

        const uint64_t id = echo_read_number(&in) >> 1;
        plain = id > last;
        last = id;
        ids[steps] = id;
        starts[steps++] = in.at;
        ended = 1;

        while (echo_read_number(&in) != 0) {
            ended = 0;
        }

        size_t hints = 0;

        for (uint64_t hint = echo_read_number(&in); hint != 0; hint = echo_read_number(&in)) {
            plain = plain && (hint & 1) == 0 && (hint >> 1) < id;
            hints++;
        }

        plain = plain && hints != 0;
    }

    // a step's new number, 1 while it is only known to be used, by how far its id is past the inputs
    uint64_t *numbers = plain && ended ? calloc(last - inputs + 1, sizeof *numbers) : NULL;
    echo_text out = { NULL, 0, 4096 };

    if (numbers != NULL) {
        numbers[last - inputs] = 1;

        for (size_t i = steps; i > 0; i--) {
            if (numbers[ids[i - 1] - inputs] == 0) {
                continue;
            }

            in.at = starts[i - 1];

            while (echo_read_number(&in) != 0) {
            }

            for (uint64_t hint = echo_read_number(&in); hint != 0; hint = echo_read_number(&in)) {
                if ((hint >> 1) > inputs) {
                    numbers[(hint >> 1) - inputs] = 1;
                }
            }
        }

        out.text = malloc(out.room);
    }

    uint64_t next = inputs;

    for (size_t i = 0; out.text != NULL && i < steps; i++) {
        if (numbers[ids[i] - inputs] == 0) {
            continue;
        }

        numbers[ids[i] - inputs] = ++next;
        in.at = starts[i];
        echo_write_number(&out, next, 0, ' ');

        for (uint64_t literal = echo_read_number(&in); literal != 0; literal = echo_read_number(&in)) {
            echo_write_number(&out, literal >> 1, (int)(literal & 1), ' ');
        }

        echo_write_number(&out, 0, 0, ' ');

        for (uint64_t hint = echo_read_number(&in); hint != 0; hint = echo_read_number(&in)) {
            const uint64_t id = hint >> 1;
            echo_write_number(&out, id > inputs ? numbers[id - inputs] : id, 0, ' ');
        }

        echo_write_number(&out, 0, 0, '\n');
    }

    if (out.text != NULL) {
        out.text[out.size] = '\0';
    }

    free(numbers);
    free(ids);
    free(starts);
    return out.text;
}

// `clauses` is little-endian int32 literals, a 0 ending each clause, in DIMACS order: LRAT numbers the
// input clauses by position. a pair: in the low byte 1 when the solver refuted them within
// `conflicts`, 2 when the search it was for moved past `epoch` first, 3 when they can hold, else 0,
// above it the clauses it learned; then the proof as text, or a `1` or a `0` per variable where the
// clauses can hold, empty where there is neither
LEAN_EXPORT lean_obj_res echo_sat_lrat(b_lean_obj_arg clauses, uint32_t conflicts, uint64_t epoch, lean_obj_arg world)
{
    (void)world;

    echo_file *proof = tmpfile();
    uint64_t verdict = 0;
    uint64_t learned = 0;
    char *text = NULL;

    if (proof != NULL) {
        CCaDiCaL *solver = ccadical_init();

        // options before the first clause: the solver accepts them only while it is still being configured
        ccadical_set_option(solver, "quiet", 1);
        ccadical_set_option(solver, "lrat", 1);
        ccadical_set_option(solver, "binary", 1);
        ccadical_limit(solver, "conflicts", (int)conflicts);
        ccadical_trace_proof(solver, proof, "proof");
        ccadical_set_terminate(solver, &epoch, echo_sat_cancelled);
        ccadical_set_learn(solver, &learned, 1 << 30, echo_sat_learned);

        const uint8_t *bytes = lean_sarray_cptr(clauses);
        const size_t count = lean_sarray_size(clauses) / 4;
        uint64_t inputs = 0;
        int variables = 0;

        for (size_t i = 0; i < count; i++) {
            const uint8_t *at = bytes + i * 4;
            const uint32_t literal = (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
            inputs += literal == 0;
            ccadical_add(solver, (int32_t)literal);

            const int variable = (int32_t)literal < 0 ? -(int32_t)literal : (int32_t)literal;
            variables = variable > variables ? variable : variables;
        }

        const int answer = ccadical_solve(solver);

        if (answer == 10) {
            text = malloc((size_t)variables + 1);

            for (int i = 0; text != NULL && i < variables; i++) {
                text[i] = ccadical_val(solver, i + 1) > 0 ? '1' : '0';
            }

            if (text != NULL) {
                text[variables] = '\0';
            }
        }

        ccadical_close_proof(solver);
        ccadical_release(solver);

        const int cancelled = __atomic_load_n(&echo_sat_epoch_now, __ATOMIC_RELAXED) != epoch;
        verdict = cancelled ? 2 : answer == 10 ? 3 : 0;

        if (answer == 20 && fflush(proof) == 0 && fseek(proof, 0, 2) == 0) {
            const long size = ftell(proof);
            uint8_t *written = size > 0 ? malloc((size_t)size) : NULL;

            if (written != NULL && fseek(proof, 0, 0) == 0 && fread(written, 1, (size_t)size, proof) == (size_t)size) {
                text = echo_trimmed(written, (size_t)size, inputs);
                verdict = text != NULL ? 1 : verdict;
            }

            free(written);
        }

        fclose(proof);
    }

    lean_object *pair = lean_alloc_ctor(0, 2, 0);
    lean_ctor_set(pair, 0, lean_box_uint64(verdict | learned << 8));
    lean_ctor_set(pair, 1, lean_mk_string(text != NULL ? text : ""));
    free(text);
    return lean_io_result_mk_ok(pair);
}
