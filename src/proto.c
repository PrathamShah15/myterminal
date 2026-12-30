#include "proto.h"

#include <string.h>

static void header(char h[MSG_HEADER], MsgType type, size_t n)
{
    uint32_t len = (uint32_t)n;
    h[0] = (char)type;
    memcpy(h + 1, &len, sizeof len);
}

bool msg_send(int fd, MsgType type, const void *data, size_t n)
{
    char small[512];
    header(small, type, n);
    if (n <= sizeof small - MSG_HEADER) {
        if (n)
            memcpy(small + MSG_HEADER, data, n);
        return write_all(fd, small, MSG_HEADER + n);
    }
    return write_all(fd, small, MSG_HEADER) && write_all(fd, data, n);
}

void msg_append(Buf *out, MsgType type, const void *data, size_t n)
{
    char h[MSG_HEADER];
    header(h, type, n);
    buf_add(out, h, sizeof h);
    buf_add(out, data, n);
}

int msg_next(const Buf *in, size_t *off, MsgType *type, const char **data, size_t *n)
{
    uint32_t len;
    if (in->len - *off < MSG_HEADER)
        return 0;
    memcpy(&len, in->s + *off + 1, sizeof len);
    if (len > MSG_MAX)
        return -1;
    if (in->len - *off - MSG_HEADER < len)
        return 0;
    *type = (MsgType)(unsigned char)in->s[*off];
    *data = in->s + *off + MSG_HEADER;
    *n = len;
    *off += MSG_HEADER + len;
    return 1;
}
