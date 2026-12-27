#define _DEFAULT_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stddef.h>

static int reads;
static int end_error;

/* Return one entry, then simulate either EOF or a mid-scan I/O error. */
static struct dirent *test_readdir(DIR *dir) {
    (void)dir;
    static struct dirent entry = {.d_name = "task"};
    if (reads++ == 0) {
        errno = EIO; /* A successful call need not leave errno clear. */
        return &entry;
    }
    if (end_error)
        errno = end_error;
    return NULL;
}

#define readdir test_readdir
#include "../../lib/file.c"
#undef readdir

int main(void) {
    VM *vm = vm_new();
    Proc *p = proc_new(vm);
    Val args[] = {val_string(p, ".", 1)};

    end_error = EIO;
    assert(file_list_dir(vm, p, args, 1) == val_int(-1));

    reads = 0;
    end_error = 0;
    Val entries = file_list_dir(vm, p, args, 1);
    assert(val_is_pair(entries));
    assert(val_is_nil(val_get_cdr(entries)));
    assert(strcmp(val_get_string(val_get_car(entries))->data, "task") == 0);
    vm_free(vm);
    return 0;
}