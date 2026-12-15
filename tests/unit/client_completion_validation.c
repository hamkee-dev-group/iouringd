#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "iouringd/submit.h"

static int write_full(int fd, const void *buf, size_t len)
{
    size_t offset = 0;
    const char *bytes = buf;

    while (offset < len) {
        ssize_t rc = write(fd, bytes + offset, len - offset);

        if (rc <= 0) {
            return -1;
        }

        offset += (size_t)rc;
    }

    return 0;
}

static int exercise_completion(struct iouringd_completion_record_v1 *completion)
{
    int fds[2];
    pid_t child;
    int status;
    int rc;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        return -1;
    }

    child = fork();
    if (child < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }

    if (child == 0) {
        close(fds[0]);

        if (write_full(fds[1], completion, sizeof(*completion)) != 0) {
            close(fds[1]);
            _exit(1);
        }

        close(fds[1]);
        _exit(0);
    }

    close(fds[1]);
    errno = 0;
    rc = iouringd_wait_completion(fds[0], completion);
    close(fds[0]);

    if (waitpid(child, &status, 0) != child) {
        return -1;
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        errno = EIO;
        return -1;
    }

    return rc;
}

static void init_valid_completion(struct iouringd_completion_record_v1 *completion)
{
    memset(completion, 0, sizeof(*completion));
    completion->header.magic = IOURINGD_PROTOCOL_WIRE_MAGIC;
    completion->header.version_major = IOURINGD_PROTOCOL_V1_MAJOR;
    completion->header.version_minor = IOURINGD_PROTOCOL_V1_MINOR;
    completion->task.task_id = 1;
    completion->task_kind.value = IOURINGD_TASK_KIND_NOP;
}

static int exercise_release_before_fd_reuse(void)
{
    struct iouringd_completion_record_v1 completion;
    unsigned char payload[8];
    size_t payload_length;
    int fds[2];
    int new_fds[2];
    int old_fd;
    pid_t child;
    int status;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        return -1;
    }

    child = fork();
    if (child < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }

    if (child == 0) {
        static const unsigned char old_payload[] = {'o', 'l', 'd'};
        struct iouringd_completion_record_v1 record;

        close(fds[0]);
        init_valid_completion(&record);
        record.task_kind.value = IOURINGD_TASK_KIND_SOCK_READ;
        record.res = 3;
        record.payload_length = 3;

        if (write_full(fds[1], &record, sizeof(record)) != 0 ||
            write_full(fds[1], old_payload, sizeof(old_payload)) != 0) {
            close(fds[1]);
            _exit(1);
        }

        close(fds[1]);
        _exit(0);
    }

    old_fd = fds[0];

    /* Buffer the SOCK_READ payload for task 1 but leave it unread. */
    if (iouringd_wait_completion(fds[0], &completion) != 0 ||
        iouringd_release_client(fds[0]) != 0) {
        close(fds[0]);
        close(fds[1]);
        waitpid(child, &status, 0);
        return -1;
    }

    close(fds[1]);
    close(fds[0]);

    if (waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return -1;
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, new_fds) != 0) {
        return -1;
    }

    if (new_fds[0] != old_fd) {
        close(new_fds[0]);
        close(new_fds[1]);
        return -1;
    }

    /* The reused descriptor must not inherit task 1's released payload. */
    errno = 0;
    if (iouringd_read_completion_payload(new_fds[0],
                                         &completion,
                                         payload,
                                         sizeof(payload),
                                         &payload_length) != -1 ||
        errno != EPROTO) {
        close(new_fds[0]);
        close(new_fds[1]);
        return -1;
    }

    close(new_fds[0]);
    close(new_fds[1]);
    return 0;
}

static int check_mismatched_length_rejected(int fd,
                                            const unsigned char *sent,
                                            uint16_t sent_length)
{
    struct iouringd_completion_record_v1 completion;
    struct iouringd_completion_record_v1 mismatched;
    unsigned char guarded[8];
    unsigned char payload[8];
    size_t payload_length;
    size_t index;

    if (iouringd_wait_completion(fd, &completion) != 0) {
        return -1;
    }

    errno = 0;
    if (iouringd_read_completion_payload(fd,
                                         &completion,
                                         payload,
                                         sent_length - 1u,
                                         &payload_length) != -1 ||
        errno != EMSGSIZE) {
        return -1;
    }

    mismatched = completion;
    mismatched.payload_length = 0;
    memset(guarded, 0xA5, sizeof(guarded));

    /* A record claiming no payload must not pass while one is buffered. */
    errno = 0;
    if (iouringd_read_completion_payload(fd,
                                         &mismatched,
                                         guarded,
                                         sizeof(guarded),
                                         &payload_length) != -1 ||
        errno != EPROTO) {
        return -1;
    }

    mismatched.payload_length = 1;

    /* Only one byte is offered, so not even that byte may be written. */
    errno = 0;
    if (iouringd_read_completion_payload(fd,
                                         &mismatched,
                                         guarded,
                                         1u,
                                         &payload_length) != -1 ||
        errno != EPROTO) {
        return -1;
    }

    for (index = 0; index < sizeof(guarded); ++index) {
        if (guarded[index] != 0xA5) {
            return -1;
        }
    }

    /* The rejected reads must leave the payload for the original record. */
    if (iouringd_read_completion_payload(fd,
                                         &completion,
                                         payload,
                                         sizeof(payload),
                                         &payload_length) != 0 ||
        payload_length != sent_length ||
        memcmp(payload, sent, sent_length) != 0) {
        return -1;
    }

    errno = 0;
    if (iouringd_read_completion_payload(fd,
                                         &completion,
                                         payload,
                                         sizeof(payload),
                                         &payload_length) != -1 ||
        errno != EPROTO) {
        return -1;
    }

    /* With nothing buffered, a record without a payload is still accepted. */
    mismatched.payload_length = 0;
    payload_length = 1u;
    if (iouringd_read_completion_payload(fd,
                                         &mismatched,
                                         NULL,
                                         0u,
                                         &payload_length) != 0 ||
        payload_length != 0u) {
        return -1;
    }

    return 0;
}

static int exercise_mismatched_length_rejected(const unsigned char *sent,
                                               uint16_t sent_length,
                                               int behind_submit_result)
{
    struct iouringd_task_id_record_v1 task;
    int fds[2];
    pid_t child;
    int status;
    int rc;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        return -1;
    }

    child = fork();
    if (child < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }

    if (child == 0) {
        struct iouringd_completion_record_v1 record;
        struct iouringd_submit_result_v1 result;

        close(fds[0]);
        init_valid_completion(&record);
        record.task_kind.value = IOURINGD_TASK_KIND_SOCK_READ;
        record.res = sent_length;
        record.payload_length = sent_length;

        memset(&result, 0, sizeof(result));
        result.task.task_id = 2;
        result.res = IOURINGD_COMPLETION_RES_OK;

        if (write_full(fds[1], &record, sizeof(record)) != 0 ||
            write_full(fds[1], sent, sent_length) != 0 ||
            (behind_submit_result != 0 &&
             write_full(fds[1], &result, sizeof(result)) != 0)) {
            close(fds[1]);
            _exit(1);
        }

        close(fds[1]);
        _exit(0);
    }

    /*
     * Reading a submit result queued behind the completion buffers the
     * completion first, so the wait below takes the pop_buffered_completion()
     * path instead of reading the socket directly.
     */
    if (behind_submit_result != 0 && iouringd_submit_nop(fds[0], &task) != 0) {
        rc = -1;
    } else {
        rc = check_mismatched_length_rejected(fds[0], sent, sent_length);
    }

    iouringd_release_client(fds[0]);
    close(fds[0]);
    close(fds[1]);

    if (waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return -1;
    }

    return rc;
}

int main(void)
{
    static const unsigned char short_payload[] = {'o', 'l', 'd'};
    static const unsigned char long_payload[] = {
        'p', 'a', 'y', 'l', 'o', 'a', 'd', '!'
    };
    struct iouringd_completion_record_v1 completion;

    init_valid_completion(&completion);
    completion.header.magic = IOURINGD_PROTOCOL_WIRE_MAGIC ^ UINT32_C(0xFF);
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.header.version_major =
        (uint16_t)(IOURINGD_PROTOCOL_V1_MAJOR + 1u);
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task.task_id = IOURINGD_TASK_ID_INVALID;
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task.task_id = IOURINGD_TASK_ID_RESERVED_MIN;
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task.task_id = IOURINGD_TASK_ID_RESERVED_MIN + UINT64_C(1);
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task.task_id = IOURINGD_TASK_ID_RESERVED_MAX;
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task_kind.value = 0;
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task_kind.value = IOURINGD_TASK_KIND_MAX_V1;
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task_kind.value = IOURINGD_TASK_KIND_SOCK_READ;
    completion.res = 4;
    completion.payload_length = 3;
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task_kind.value = IOURINGD_TASK_KIND_FILE_READ;
    completion.res = 4;
    completion.payload_length = 3;
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task_kind.value = IOURINGD_TASK_KIND_ACCEPT;
    completion.res = 0;
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.task_kind.value = IOURINGD_TASK_KIND_ACCEPT;
    completion.res = 7;
    if (exercise_completion(&completion) != 0) {
        return 1;
    }

    init_valid_completion(&completion);
    completion.header.version_minor =
        (uint16_t)(IOURINGD_PROTOCOL_V1_MINOR + 1u);
    if (exercise_completion(&completion) != -1 || errno != EPROTO) {
        return 1;
    }

    if (exercise_release_before_fd_reuse() != 0) {
        return 1;
    }

    if (exercise_mismatched_length_rejected(short_payload,
                                            sizeof(short_payload),
                                            0) != 0 ||
        exercise_mismatched_length_rejected(long_payload,
                                            sizeof(long_payload),
                                            0) != 0 ||
        exercise_mismatched_length_rejected(long_payload,
                                            sizeof(long_payload),
                                            1) != 0) {
        return 1;
    }

    return 0;
}
