#include <lean/lean.h>

// what the search running on this thread has worked out. a value a global reference holds is shared
// with every thread, so the runtime copies the whole table at each insert; one only its own thread
// reaches is written in place
static _Thread_local lean_object *echo_memos = NULL;

LEAN_EXPORT lean_obj_res echo_memos_get(void)
{
    if (echo_memos == NULL) {
        return lean_box(0);
    }

    lean_inc(echo_memos);
    lean_object *some = lean_alloc_ctor(1, 1, 0);
    lean_ctor_set(some, 0, echo_memos);
    return some;
}

LEAN_EXPORT lean_obj_res echo_memos_set(lean_obj_arg memos)
{
    lean_object *before = echo_memos;
    echo_memos = memos;

    if (before != NULL) {
        lean_dec(before);
    }

    return lean_box(0);
}

LEAN_EXPORT lean_obj_res echo_memos_drop(void)
{
    lean_object *before = echo_memos;
    echo_memos = NULL;

    if (before != NULL) {
        lean_dec(before);
    }

    return lean_box(0);
}
