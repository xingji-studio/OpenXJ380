#define ALL_IMPLEMENTATION

#include <errno.h>
#include <fs/vfs/vfs.h>
#include <id_alloc.h>
#include <ioctl.h>
#include <krlibc.h>
#include <proto.hpp>
#include <pty.h>
#include <syscall/signal.h>
#include <task/pcb.h>
#include <task/poll.h>
#include <task/scheduler.h>

static int                 ptmx_fsid = 0;
static int                 pts_fsid  = 0;
static struct llist_header ptmx_list_head;
static spin_t              pty_global_lock = SPIN_INIT;
static id_allocator_t     *pty_allocator   = NULL;
static vfs_node_t          pts_root        = NULL;

static constexpr uint8_t PTY_INPUT_END = 1;
static constexpr uint8_t PTY_INPUT_EOF = 2;

static size_t pts_write_inner(pty_handle_t *pair, const uint8_t *in, size_t size);

static int pty_dummy()
{
    return -ENOSYS;
}

static int pty_str_to_int(const char *str, int *result)
{
    if (str == NULL || *str == '\0' || result == NULL) return -EINVAL;

    int value = 0;
    for (; *str != '\0'; str++)
    {
        if (*str < '0' || *str > '9') return -EINVAL;
        value = value * 10 + (*str - '0');
    }

    *result = value;
    return 0;
}

static int pty_id_alloc()
{
    spin_lock(&pty_global_lock);
    int ret = id_alloc(pty_allocator);
    spin_unlock(&pty_global_lock);
    return ret;
}

static void pty_id_free(int id)
{
    spin_lock(&pty_global_lock);
    id_free(pty_allocator, (uint32_t)id);
    spin_unlock(&pty_global_lock);
}

static void pty_termios_default(struct termios *term)
{
    memset(term, 0, sizeof(*term));
    term->c_iflag = ICRNL | IXON | BRKINT | ISTRIP | INPCK;
    term->c_oflag = OPOST | ONLCR;
    term->c_cflag = B38400 | CS8 | CREAD | HUPCL;
    term->c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL;

    term->c_cc[VINTR]  = 3;
    term->c_cc[VQUIT]  = 28;
    term->c_cc[VERASE] = 127;
    term->c_cc[VKILL]  = 21;
    term->c_cc[VEOF]   = 4;
    term->c_cc[VTIME]  = 0;
    term->c_cc[VMIN]   = 1;
    term->c_cc[VSTART] = 17;
    term->c_cc[VSTOP]  = 19;
    term->c_cc[VSUSP]  = 26;
}

static pty_handle_t *pty_find_locked(int id)
{
    pty_handle_t *pos;
    pty_handle_t *n;

    llist_for_each(pos, n, &ptmx_list_head, list_node)
    {
        if (pos->id == id) return pos;
    }
    return NULL;
}

static void pty_pair_destroy_locked(pty_handle_t *pair)
{
    if (pair->slave_node != NULL && pair->slave_node->parent != NULL)
    {
        bool slave_is_open = pair->slave_node->handle != NULL;
        vfs_child_lock();
        pair->slave_node->parent->child = list_delete(pair->slave_node->parent->child, pair->slave_node);
        vfs_child_unlock();
        pair->slave_node->handle = NULL;
        pair->slave_node->parent = NULL;
        if (!slave_is_open)
        {
            free(pair->slave_node->name);
            free(pair->slave_node);
        }
    }

    llist_delete(&pair->list_node);
    id_free(pty_allocator, (uint32_t)pair->id);
    free(pair->master_buffer);
    free(pair->slave_buffer);
    free(pair);
}

static size_t ptmx_data_available(pty_handle_t *pair)
{
    return pair->ptr_master;
}

static size_t pts_data_available(pty_handle_t *pair)
{
    if (!(pair->term.c_lflag & ICANON)) return pair->ptr_slave;

    for (size_t i = 0; i < pair->ptr_slave; i++)
    {
        if (pair->input_flags[i] & PTY_INPUT_END) return i + 1;
    }
    return 0;
}

static void pts_ctrl_assign(pty_handle_t *pair)
{
    tcb_t task = get_current_task();
    pair->ctrl_pgid = task != NULL && task->parent_group != NULL ? (int)task->parent_group->pid : 0;
}

static void ptmx_open(void *parent, const char *name, vfs_node_t node)
{
    UNUSED(parent, name);

    pty_handle_t *pair = (pty_handle_t *)calloc(1, sizeof(pty_handle_t));
    if (pair == NULL) return;

    llist_init_head(&pair->list_node);
    pty_termios_default(&pair->term);
    pair->input_speed = pair->output_speed = 38400;
    pair->win.ws_row    = 24;
    pair->win.ws_col    = 80;
    pair->tty_kbmode    = K_XLATE;
    pair->master_buffer = (uint8_t *)calloc(1, PTY_BUFF_SIZE);
    pair->slave_buffer  = (uint8_t *)calloc(1, PTY_BUFF_SIZE);
    pair->id            = pty_id_alloc();
    pair->master_fds    = 1;
    pair->lock          = SPIN_INIT;

    if (pair->id < 0 || pair->master_buffer == NULL || pair->slave_buffer == NULL || pts_root == NULL)
    {
        if (pair->id >= 0) pty_id_free(pair->id);
        free(pair->master_buffer);
        free(pair->slave_buffer);
        free(pair);
        return;
    }

    char slave_name[16];
    snprintf(slave_name, sizeof(slave_name), "%d", pair->id);

    vfs_node_t old_slave = vfs_do_search(pts_root, slave_name);
    if (old_slave != NULL)
    {
        vfs_child_lock();
        pts_root->child = list_delete(pts_root->child, old_slave);
        vfs_child_unlock();
        old_slave->parent = NULL;
        old_slave->handle = NULL;
    }

    vfs_node_t slave = vfs_node_alloc(pts_root, slave_name);
    if (slave == NULL)
    {
        pty_id_free(pair->id);
        free(pair->master_buffer);
        free(pair->slave_buffer);
        free(pair);
        return;
    }

    slave->type        = file_pts;
    slave->fsid        = pts_fsid;
    slave->handle      = NULL;
    slave->mode        = 0666;
    slave->size        = (uint64_t)-1;
    pair->slave_node   = slave;
    pair->master_node  = node;

    vfs_node_t dev_node = node->parent;
    if (dev_node != NULL)
    {
        vfs_child_lock();
        dev_node->child = list_delete(dev_node->child, node);
        vfs_child_unlock();
        node->parent = NULL;

        vfs_node_t new_ptmx = vfs_node_alloc(dev_node, "ptmx");
        if (new_ptmx != NULL)
        {
            new_ptmx->type   = file_ptmx;
            new_ptmx->fsid   = ptmx_fsid;
            new_ptmx->handle = NULL;
            new_ptmx->mode   = 0666;
            new_ptmx->size   = (uint64_t)-1;
        }
    }

    node->handle       = pair;
    node->type         = file_ptmx;
    node->fsid         = ptmx_fsid;
    node->refcount     = 1;
    node->size         = (uint64_t)-1;
    node->mode         = 0666;

    spin_lock(&pty_global_lock);
    llist_append(&ptmx_list_head, &pair->list_node);
    spin_unlock(&pty_global_lock);
}

static void ptmx_close(void *handle)
{
    pty_handle_t *pair = (pty_handle_t *)handle;
    if (pair == NULL) return;

    spin_lock(&pair->lock);
    if (pair->master_fds > 0) pair->master_fds--;
    bool destroy = pair->master_fds == 0 && pair->slave_fds == 0;
    spin_unlock(&pair->lock);

    if (destroy)
    {
        spin_lock(&pty_global_lock);
        pty_pair_destroy_locked(pair);
        spin_unlock(&pty_global_lock);
    }
}

static size_t ptmx_read(void *file, void *addr, size_t offset, size_t size)
{
    UNUSED(offset);
    pty_handle_t *pair = (pty_handle_t *)file;
    if (pair == NULL || addr == NULL) return VFS_STATUS_FAILED;
    if (size == 0) return 0;

    while (true)
    {
        spin_lock(&pair->lock);
        if (ptmx_data_available(pair) > 0)
        {
            spin_unlock(&pair->lock);
            break;
        }
        if (pair->slave_fds == 0)
        {
            spin_unlock(&pair->lock);
            return 0;
        }
        spin_unlock(&pair->lock);
        scheduler_yield();
    }

    spin_lock(&pair->lock);
    size_t to_copy = MIN(size, ptmx_data_available(pair));
    memcpy(addr, pair->master_buffer, to_copy);
    memmove(pair->master_buffer, pair->master_buffer + to_copy, pair->ptr_master - to_copy);
    pair->ptr_master -= to_copy;
    spin_unlock(&pair->lock);
    return to_copy;
}

static bool pty_cc_matches(const struct termios *term, unsigned int index, uint8_t ch)
{
    // Linux uses zero for a disabled control character; NUL remains ordinary input.
    return term->c_cc[index] != 0 && term->c_cc[index] == ch;
}

static bool pty_echo_bytes(pty_handle_t *pair, const uint8_t *bytes, size_t size)
{
    size_t needed = size;
    if ((pair->term.c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR))
    {
        for (size_t i = 0; i < size; i++)
            if (bytes[i] == '\n') needed++;
    }
    if (needed > PTY_BUFF_SIZE - pair->ptr_master) return false;
    pts_write_inner(pair, bytes, size);
    return true;
}

static bool pty_echo_control(const struct termios *term, uint8_t ch)
{
    return (term->c_lflag & ECHOCTL) && (ch < 32 || ch == 127) && ch != '\t' && ch != '\n';
}

static bool pty_echo_char(pty_handle_t *pair, uint8_t ch)
{
    uint32_t flags = pair->term.c_lflag;
    if (!(flags & ECHO) && !((flags & ICANON) && (flags & ECHONL) && ch == '\n')) return true;
    if (pty_echo_control(&pair->term, ch))
    {
        uint8_t echo[2] = {'^', (uint8_t)(ch == 127 ? '?' : ch + '@')};
        return pty_echo_bytes(pair, echo, sizeof(echo));
    }
    return pty_echo_bytes(pair, &ch, 1);
}

static void pty_flush_input(pty_handle_t *pair)
{
    pair->ptr_slave       = 0;
    pair->canonical_start = 0;
}

// Called with pair->lock held. No allocation, waiting, or signal delivery here.
// A false result leaves the byte unconsumed, so a full queue can be retried safely.
static bool pty_input_byte(pty_handle_t *pair, uint8_t ch, int *signal)
{
    *signal = 0;
    const struct termios *term = &pair->term;
    uint32_t flags = term->c_lflag;
    bool canonical = (flags & ICANON) != 0;
    if (ch == '\r')
    {
        if (term->c_iflag & IGNCR) return true;
        if (term->c_iflag & ICRNL) ch = '\n';
    }
    else if (ch == '\n' && (term->c_iflag & INLCR)) ch = '\r';

    if (flags & ISIG)
    {
        if (pty_cc_matches(term, VINTR, ch)) *signal = SIGINT;
        else if (pty_cc_matches(term, VQUIT, ch)) *signal = SIGQUIT;
        else if (pty_cc_matches(term, VSUSP, ch)) *signal = SIGTSTP;
        if (*signal != 0)
        {
            if (!(flags & NOFLSH))
            {
                pty_flush_input(pair);
                pair->ptr_master = 0;
            }
            // A full echo queue must never prevent interrupting the foreground job.
            pty_echo_char(pair, ch);
            return true;
        }
    }

    if (canonical && pty_cc_matches(term, VERASE, ch))
    {
        if (pair->ptr_slave == pair->canonical_start) return true;
        if (flags & ECHO)
        {
            if (flags & ECHOE)
            {
                const uint8_t erase[] = {'\b', ' ', '\b', '\b', ' ', '\b'};
                size_t count = pty_echo_control(term, pair->slave_buffer[pair->ptr_slave - 1]) ? 6 : 3;
                if (!pty_echo_bytes(pair, erase, count)) return false;
            }
            else if (!pty_echo_char(pair, ch)) return false;
        }
        pair->ptr_slave--;
        return true;
    }
    if (canonical && pty_cc_matches(term, VKILL, ch))
    {
        if (flags & ECHO)
        {
            if (flags & ECHOK)
            {
                const uint8_t newline = '\n';
                if (!pty_echo_bytes(pair, &newline, 1)) return false;
            }
            else if (!pty_echo_char(pair, ch)) return false;
        }
        pair->ptr_slave = pair->canonical_start;
        return true;
    }

    bool eof = canonical && pty_cc_matches(term, VEOF, ch);
    bool end = canonical && (eof || ch == '\n' || pty_cc_matches(term, VEOL, ch) ||
                             ((flags & IEXTEN) && pty_cc_matches(term, VEOL2, ch)));
    // Reserve the final slot for a delimiter. Discard excess bytes of an overlong
    // unfinished line instead of blocking forever before Enter/Erase can arrive.
    if (canonical && !end && pair->ptr_slave >= PTY_BUFF_SIZE - 1 && pair->canonical_start == 0) return true;
    if (pair->ptr_slave == PTY_BUFF_SIZE) return false;
    if (!eof && !pty_echo_char(pair, ch)) return false;

    size_t pos = pair->ptr_slave++;
    pair->slave_buffer[pos] = eof ? 0 : ch;
    pair->input_flags[pos] = end ? PTY_INPUT_END | (eof ? PTY_INPUT_EOF : 0) : 0;
    if (end) pair->canonical_start = pair->ptr_slave;
    return true;
}

static size_t ptmx_write(void *file, const void *addr, size_t offset, size_t size)
{
    UNUSED(offset);
    pty_handle_t *pair = (pty_handle_t *)file;
    if (pair == NULL || addr == NULL) return VFS_STATUS_FAILED;

    const uint8_t *input = (const uint8_t *)addr;
    size_t written = 0;
    while (written < size)
    {
        int signal = 0;
        spin_lock(&pair->lock);
        if (pair->slave_fds == 0)
        {
            spin_unlock(&pair->lock);
            return written != 0 ? written : (size_t)-EIO;
        }
        bool consumed = pty_input_byte(pair, input[written], &signal);
        int pgid = pair->ctrl_pgid;
        spin_unlock(&pair->lock);

        if (signal != 0 && pgid > 0) signal_send_group(pgid, signal);
        if (consumed) written++;
        else
        {
            if (written != 0) return written;
            if (signals_pending_quick(get_current_task())) return (size_t)-EINTR;
            scheduler_yield();
        }
    }
    return written;
}

static errno_t ptmx_ioctl(void *handle, size_t request, void *arg)
{
    pty_handle_t *pair = (pty_handle_t *)handle;
    if (pair == NULL) return -ENOTTY;

    uint32_t req = (uint32_t)request;
    errno_t ret = EOK;
    spin_lock(&pair->lock);
    switch (req)
    {
    case TIOCSPTLCK:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        pair->locked = (*(int *)arg) != 0;
        break;
    case TIOCGPTN:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        *(int *)arg = pair->id;
        break;
    case TIOCGPTLCK:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        *(int *)arg = pair->locked ? 1 : 0;
        break;
    case TIOCGWINSZ:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        memcpy(arg, &pair->win, sizeof(pair->win));
        break;
    case TIOCSWINSZ:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        memcpy(&pair->win, arg, sizeof(pair->win));
        break;
    default:
        ret = -ENOTTY;
        break;
    }
    spin_unlock(&pair->lock);
    return ret;
}

static errno_t ptmx_poll(void *file, size_t events)
{
    pty_handle_t *pair = (pty_handle_t *)file;
    if (pair == NULL) return VFS_STATUS_FAILED;

    int revents = 0;
    spin_lock(&pair->lock);
    if (ptmx_data_available(pair) > 0 && (events & EPOLLIN)) revents |= EPOLLIN;
    if (pair->ptr_slave < PTY_BUFF_SIZE && (events & EPOLLOUT)) revents |= EPOLLOUT;
    if (pair->slave_fds == 0) revents |= EPOLLHUP;
    spin_unlock(&pair->lock);
    return revents;
}

static vfs_node_t ptmx_dup(vfs_node_t node)
{
    pty_handle_t *pair = (pty_handle_t *)node->handle;
    if (pair != NULL)
    {
        spin_lock(&pair->lock);
        pair->master_fds++;
        spin_unlock(&pair->lock);
    }
    return node;
}

static void pts_open(void *parent, const char *name, vfs_node_t node)
{
    UNUSED(parent);

    int id;
    if (pty_str_to_int(name, &id) < 0) return;

    spin_lock(&pty_global_lock);
    pty_handle_t *pair = pty_find_locked(id);
    if (pair == NULL || pair->locked)
    {
        spin_unlock(&pty_global_lock);
        return;
    }

    spin_lock(&pair->lock);
    pair->slave_fds++;
    node->handle = pair;
    node->type   = file_pts;
    node->fsid   = pts_fsid;
    node->size   = (uint64_t)-1;
    node->mode   = 0666;
    if (pair->slave_node == NULL) pair->slave_node = node;
    spin_unlock(&pair->lock);
    spin_unlock(&pty_global_lock);
}

static void pts_close(void *handle)
{
    pty_handle_t *pair = (pty_handle_t *)handle;
    if (pair == NULL) return;

    spin_lock(&pair->lock);
    if (pair->slave_fds > 0) pair->slave_fds--;
    bool destroy = pair->master_fds == 0 && pair->slave_fds == 0;
    spin_unlock(&pair->lock);

    if (destroy)
    {
        spin_lock(&pty_global_lock);
        pty_pair_destroy_locked(pair);
        spin_unlock(&pty_global_lock);
    }
}

static size_t pts_read(void *file, void *addr, size_t offset, size_t size)
{
    UNUSED(offset);
    pty_handle_t *pair = (pty_handle_t *)file;
    if (pair == NULL || addr == NULL) return VFS_STATUS_FAILED;
    if (size == 0) return 0;

    while (true)
    {
        spin_lock(&pair->lock);
        size_t available = pts_data_available(pair);
        if (available == 0 && pair->master_fds == 0) available = pair->ptr_slave;
        if (available > 0)
        {
            bool eof = (pair->term.c_lflag & ICANON) && (pair->input_flags[available - 1] & PTY_INPUT_EOF);
            size_t to_copy = MIN(size, available - (eof ? 1 : 0));
            size_t consumed = to_copy;
            if (eof && to_copy == available - 1) consumed++;
            memcpy(addr, pair->slave_buffer, to_copy);
            memmove(pair->slave_buffer, pair->slave_buffer + consumed, pair->ptr_slave - consumed);
            memmove(pair->input_flags, pair->input_flags + consumed, pair->ptr_slave - consumed);
            pair->ptr_slave -= consumed;
            pair->canonical_start = pair->canonical_start > consumed ? pair->canonical_start - consumed : 0;
            spin_unlock(&pair->lock);
            return to_copy;
        }
        if (pair->master_fds == 0)
        {
            spin_unlock(&pair->lock);
            return 0;
        }
        spin_unlock(&pair->lock);
        if (signals_pending_quick(get_current_task())) return (size_t)-EINTR;
        scheduler_yield();
    }
}

static size_t pts_write_inner(pty_handle_t *pair, const uint8_t *in, size_t size)
{
    size_t written = 0;
    bool translate = (pair->term.c_oflag & OPOST) && (pair->term.c_oflag & ONLCR);

    for (size_t i = 0; i < size; i++)
    {
        uint8_t ch = in[i];
        if (translate && ch == '\n')
        {
            if (pair->ptr_master + 2 > PTY_BUFF_SIZE) break;
            pair->master_buffer[pair->ptr_master++] = '\r';
            pair->master_buffer[pair->ptr_master++] = '\n';
        }
        else
        {
            if (pair->ptr_master + 1 > PTY_BUFF_SIZE) break;
            pair->master_buffer[pair->ptr_master++] = ch;
        }
        written++;
    }

    return written;
}

static size_t pts_write(void *file, const void *addr, size_t offset, size_t size)
{
    UNUSED(offset);
    pty_handle_t *pair = (pty_handle_t *)file;
    if (pair == NULL || addr == NULL) return VFS_STATUS_FAILED;
    if (size == 0) return 0;
    bool translate = (pair->term.c_oflag & OPOST) && (pair->term.c_oflag & ONLCR);
    size_t min_space = translate ? 2 : 1;

    while (true)
    {
        spin_lock(&pair->lock);
        if (pair->master_fds == 0)
        {
            spin_unlock(&pair->lock);
            return (size_t)-EIO;
        }
        if (PTY_BUFF_SIZE - pair->ptr_master >= min_space)
        {
            spin_unlock(&pair->lock);
            break;
        }
        spin_unlock(&pair->lock);
        scheduler_yield();
    }

    spin_lock(&pair->lock);
    size_t written = pts_write_inner(pair, (const uint8_t *)addr, size);
    spin_unlock(&pair->lock);
    return written;
}

static void pty_set_termios(pty_handle_t *pair, const struct termios *term, bool flush)
{
    if (flush) pty_flush_input(pair);
    if ((pair->term.c_lflag ^ term->c_lflag) & ICANON)
    {
        // Keep typeahead when readline changes modes, but never expose internal EOF markers.
        size_t out = 0;
        for (size_t i = 0; i < pair->ptr_slave; i++)
        {
            if (pair->input_flags[i] & PTY_INPUT_EOF) continue;
            pair->slave_buffer[out] = pair->slave_buffer[i];
            pair->input_flags[out++] = 0;
        }
        pair->ptr_slave = out;
        pair->canonical_start = 0;
        if ((term->c_lflag & ICANON) && out != 0)
        {
            pair->input_flags[out - 1] = PTY_INPUT_END;
            pair->canonical_start = out;
        }
    }
    memcpy(&pair->term, term, sizeof(pair->term));
}

// Linux x86-64 uses 0x1000 for BOTHER, while XJ380 uses it for native B38400.
static constexpr uint32_t LINUX_CBAUD = 0x0000100fU;
static constexpr uint32_t LINUX_CIBAUD = 0x100f0000U;
static constexpr uint32_t LINUX_BOTHER = 0x00001000U;
static constexpr uint32_t LINUX_IBSHIFT = 16;

struct LinuxBaudRate
{
    uint32_t code;
    uint32_t speed;
};

static constexpr LinuxBaudRate LINUX_BAUD_RATES[] =
{
    {0x0000U, 0U},
    {0x0001U, 50U},
    {0x0002U, 75U},
    {0x0003U, 110U},
    {0x0004U, 134U},
    {0x0005U, 150U},
    {0x0006U, 200U},
    {0x0007U, 300U},
    {0x0008U, 600U},
    {0x0009U, 1200U},
    {0x000aU, 1800U},
    {0x000bU, 2400U},
    {0x000cU, 4800U},
    {0x000dU, 9600U},
    {0x000eU, 19200U},
    {0x000fU, 38400U},
    {0x1001U, 57600U},
    {0x1002U, 115200U},
    {0x1003U, 230400U},
    {0x1004U, 460800U},
    {0x1005U, 500000U},
    {0x1006U, 576000U},
    {0x1007U, 921600U},
    {0x1008U, 1000000U},
    {0x1009U, 1152000U},
    {0x100aU, 1500000U},
    {0x100bU, 2000000U},
    {0x100cU, 2500000U},
    {0x100dU, 3000000U},
    {0x100eU, 3500000U},
    {0x100fU, 4000000U},
};

static bool pty_linux_baud_rate(uint32_t code, uint32_t *speed)
{
    if (speed == nullptr) return false;
    for (const auto &rate : LINUX_BAUD_RATES)
    {
        if (rate.code == code)
        {
            *speed = rate.speed;
            return true;
        }
    }
    return false;
}

static uint32_t pty_linux_baud_code(uint32_t speed)
{
    for (const auto &rate : LINUX_BAUD_RATES)
    {
        if (rate.speed == speed) return rate.code;
    }
    return LINUX_BOTHER;
}

static bool pty_linux_speeds_from_cflag(uint32_t cflag, uint32_t explicit_input_speed, uint32_t explicit_output_speed,
                                        bool has_explicit_speeds, uint32_t current_input_speed,
                                        uint32_t current_output_speed, uint32_t *input_speed, uint32_t *output_speed)
{
    if (input_speed == nullptr || output_speed == nullptr) return false;

    uint32_t output_code = cflag & LINUX_CBAUD;
    uint32_t resolved_output_speed = current_output_speed;
    if (output_code == LINUX_BOTHER)
    {
        if (has_explicit_speeds) resolved_output_speed = explicit_output_speed;
    }
    else if (!pty_linux_baud_rate(output_code, &resolved_output_speed))
    {
        return false;
    }

    uint32_t input_code = (cflag & LINUX_CIBAUD) >> LINUX_IBSHIFT;
    uint32_t resolved_input_speed = resolved_output_speed;
    if (input_code == LINUX_BOTHER)
    {
        if (has_explicit_speeds) resolved_input_speed = explicit_input_speed;
        else resolved_input_speed = current_input_speed;
    }
    else if (input_code != 0 && !pty_linux_baud_rate(input_code, &resolved_input_speed))
    {
        return false;
    }

    *input_speed = resolved_input_speed;
    *output_speed = resolved_output_speed;
    return true;
}

static uint32_t pty_native_cflag_from_linux(uint32_t cflag, uint32_t output_speed)
{
    uint32_t native_cflag = cflag & ~(LINUX_CBAUD | LINUX_CIBAUD);
    if (output_speed == 38400U) native_cflag |= B38400;
    return native_cflag;
}

static uint32_t pty_linux_cflag_from_native(uint32_t cflag, uint32_t input_speed, uint32_t output_speed)
{
    uint32_t linux_cflag = cflag & ~(LINUX_CBAUD | LINUX_CIBAUD);
    linux_cflag |= pty_linux_baud_code(output_speed);
    if (input_speed != output_speed)
        linux_cflag |= pty_linux_baud_code(input_speed) << LINUX_IBSHIFT;
    return linux_cflag;
}

static bool pty_current_task_uses_linux_abi()
{
    tcb_t task = get_current_task();
    return task != nullptr && task->parent_group != nullptr && task->parent_group->linux_abi;
}

static errno_t pts_ioctl(void *handle, size_t request, void *arg)
{
    pty_handle_t *pair = (pty_handle_t *)handle;
    if (pair == NULL) return -ENOTTY;

    uint32_t req = (uint32_t)request;
    errno_t ret = EOK;
    const bool linux_abi = pty_current_task_uses_linux_abi();
    const bool wait_for_output = req == TCSETSW || req == TCSETSF || req == TCSETSW2 || req == TCSETSF2;
    // Keep the lock from the empty-queue check through the termios update.
    for (;;)
    {
        spin_lock(&pair->lock);
        if (!wait_for_output || pair->ptr_master == 0 || pair->master_fds == 0) break;
        spin_unlock(&pair->lock);
        if (signals_pending_quick(get_current_task())) return -EINTR;
        scheduler_yield();
    }
    switch (req)
    {
    case TIOCGWINSZ:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        memcpy(arg, &pair->win, sizeof(pair->win));
        break;
    case TIOCSWINSZ:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        memcpy(&pair->win, arg, sizeof(pair->win));
        break;
    case TIOCSCTTY:
        pts_ctrl_assign(pair);
        break;
    case TCGETS2:
    {
        auto *out = static_cast<LinuxTermios2 *>(arg);
        if (!out) { ret = -EFAULT; break; }
        out->iflag = pair->term.c_iflag;
        out->oflag = pair->term.c_oflag;
        out->cflag = pty_linux_cflag_from_native(pair->term.c_cflag, pair->input_speed, pair->output_speed);
        out->lflag = pair->term.c_lflag;
        out->line = pair->term.c_line;
        memcpy(out->cc, pair->term.c_cc, sizeof(out->cc));
        out->ispeed = pair->input_speed;
        out->ospeed = pair->output_speed;
        break;
    }
    case TCSETS2:
    case TCSETSW2:
    case TCSETSF2:
    {
        const auto *in = static_cast<const LinuxTermios2 *>(arg);
        if (!in) { ret = -EFAULT; break; }
        uint32_t input_speed;
        uint32_t output_speed;
        if (!pty_linux_speeds_from_cflag(in->cflag, in->ispeed, in->ospeed, true, pair->input_speed,
                                         pair->output_speed, &input_speed, &output_speed))
        {
            ret = -EINVAL;
            break;
        }

        struct termios next = pair->term;
        next.c_iflag = in->iflag;
        next.c_oflag = in->oflag;
        next.c_cflag = pty_native_cflag_from_linux(in->cflag, output_speed);
        next.c_lflag = in->lflag;
        next.c_line = in->line;
        memcpy(next.c_cc, in->cc, sizeof(in->cc));
        pty_set_termios(pair, &next, req == TCSETSF2);
        pair->input_speed = input_speed;
        pair->output_speed = output_speed;
        break;
    }
    case TCGETS:
    {
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        if (linux_abi)
        {
            auto *out = static_cast<LinuxTermios *>(arg);
            out->iflag = pair->term.c_iflag;
            out->oflag = pair->term.c_oflag;
            out->cflag = pty_linux_cflag_from_native(pair->term.c_cflag, pair->input_speed, pair->output_speed);
            out->lflag = pair->term.c_lflag;
            out->line = pair->term.c_line;
            memcpy(out->cc, pair->term.c_cc, sizeof(out->cc));
        }
        else
        {
            memcpy(arg, &pair->term, sizeof(pair->term));
        }
        break;
    }
    case TCSETS:
    case TCSETSW:
    case TCSETSF:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        {
            struct termios next = pair->term;
            uint32_t input_speed = pair->input_speed;
            uint32_t output_speed = pair->output_speed;
            if (linux_abi)
            {
                const auto *in = static_cast<const LinuxTermios *>(arg);
                next.c_iflag = in->iflag;
                next.c_oflag = in->oflag;
                next.c_cflag = in->cflag;
                next.c_lflag = in->lflag;
                next.c_line = in->line;
                memcpy(next.c_cc, in->cc, sizeof(in->cc));
                if (sizeof(next.c_cc) > sizeof(in->cc))
                    memset(next.c_cc + sizeof(in->cc), 0, sizeof(next.c_cc) - sizeof(in->cc));

                if (!pty_linux_speeds_from_cflag(next.c_cflag, 0, 0, false, pair->input_speed,
                                                 pair->output_speed, &input_speed, &output_speed))
                {
                    ret = -EINVAL;
                    break;
                }
                next.c_cflag = pty_native_cflag_from_linux(next.c_cflag, output_speed);
            }
            else
            {
                next = *(const struct termios *)arg;
                output_speed = (next.c_cflag & B38400) ? 38400U : 0U;
                input_speed = output_speed;
            }
            pty_set_termios(pair, &next, req == TCSETSF);
            pair->input_speed = input_speed;
            pair->output_speed = output_speed;
        }
        break;
    case TIOCGPGRP:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        *(int *)arg = pair->ctrl_pgid != 0 ? pair->ctrl_pgid : get_current_task()->parent_group->pid;
        break;
    case TIOCSPGRP:
        if (arg != NULL) pair->ctrl_pgid = *(int *)arg;
        break;
    case KDGKBMODE:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        *(int *)arg = pair->tty_kbmode;
        break;
    case KDSKBMODE:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        pair->tty_kbmode = *(int *)arg;
        break;
    case VT_SETMODE:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        memcpy(&pair->vt_mode, arg, sizeof(pair->vt_mode));
        break;
    case VT_GETMODE:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        memcpy(arg, &pair->vt_mode, sizeof(pair->vt_mode));
        break;
    case VT_ACTIVATE:
    case VT_WAITACTIVE:
    case TIOCNOTTY:
        break;
    case VT_GETSTATE:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        ((struct vt_state *)arg)->v_active = 2;
        ((struct vt_state *)arg)->v_state  = 0;
        break;
    case VT_OPENQRY:
        if (arg == NULL)
        {
            ret = -EFAULT;
            break;
        }
        *(int *)arg = 2;
        break;
    default:
        ret = -ENOTTY;
        break;
    }
    spin_unlock(&pair->lock);
    return ret;
}

static errno_t pts_poll(void *file, size_t events)
{
    pty_handle_t *pair = (pty_handle_t *)file;
    if (pair == NULL) return VFS_STATUS_FAILED;

    int revents = 0;
    spin_lock(&pair->lock);
    if ((pair->master_fds == 0 || pts_data_available(pair) > 0) && (events & EPOLLIN)) revents |= EPOLLIN;
    if (pair->master_fds == 0) revents |= EPOLLHUP;
    if (pair->ptr_master < PTY_BUFF_SIZE && (events & EPOLLOUT)) revents |= EPOLLOUT;
    spin_unlock(&pair->lock);
    return revents;
}

static vfs_node_t pts_dup(vfs_node_t node)
{
    pty_handle_t *pair = (pty_handle_t *)node->handle;
    if (pair != NULL)
    {
        spin_lock(&pair->lock);
        pair->slave_fds++;
        spin_unlock(&pair->lock);
    }
    return node;
}

static errno_t pty_stat(void *handle, vfs_node_t node)
{
    UNUSED(handle);
    node->size = (uint64_t)-1;
    return EOK;
}

static struct vfs_callback ptmx_callbacks = {
    .mount    = (vfs_mount_t)pty_dummy,
    .unmount  = (vfs_unmount_t)pty_dummy,
    .open     = ptmx_open,
    .close    = ptmx_close,
    .read     = ptmx_read,
    .write    = ptmx_write,
    .readlink = (vfs_readlink_t)pty_dummy,
    .mkdir    = (vfs_mk_t)pty_dummy,
    .mkfile   = (vfs_mk_t)pty_dummy,
    .link     = (vfs_mk_t)pty_dummy,
    .symlink  = (vfs_mk_t)pty_dummy,
    .stat     = pty_stat,
    .ioctl    = ptmx_ioctl,
    .dup      = ptmx_dup,
    .poll     = ptmx_poll,
    .map      = (vfs_mapfile_t)pty_dummy,
    .resize   = (vfs_resize_t)pty_dummy,
    .del      = (vfs_del_t)pty_dummy,
    .rename   = (vfs_rename_t)pty_dummy,
};

static struct vfs_callback pts_callbacks = {
    .mount    = (vfs_mount_t)pty_dummy,
    .unmount  = (vfs_unmount_t)pty_dummy,
    .open     = pts_open,
    .close    = pts_close,
    .read     = pts_read,
    .write    = pts_write,
    .readlink = (vfs_readlink_t)pty_dummy,
    .mkdir    = (vfs_mk_t)pty_dummy,
    .mkfile   = (vfs_mk_t)pty_dummy,
    .link     = (vfs_mk_t)pty_dummy,
    .symlink  = (vfs_mk_t)pty_dummy,
    .stat     = pty_stat,
    .ioctl    = pts_ioctl,
    .dup      = pts_dup,
    .poll     = pts_poll,
    .map      = (vfs_mapfile_t)pty_dummy,
    .resize   = (vfs_resize_t)pty_dummy,
    .del      = (vfs_del_t)pty_dummy,
    .rename   = (vfs_rename_t)pty_dummy,
};

void pty_init()
{
    if (pty_allocator != NULL) return;

    pty_allocator = id_allocator_create(MAX_PTY_DEVICE);
    llist_init_head(&ptmx_list_head);

    ptmx_fsid = vfs_regist("ptyfs_master", &ptmx_callbacks, 0, 0x50544d58);
    pts_fsid  = vfs_regist("ptyfs_slave", &pts_callbacks, 0, 0x50545346);
    if (pty_allocator == NULL || ptmx_fsid == VFS_STATUS_FAILED || pts_fsid == VFS_STATUS_FAILED)
    {
        write_serial_fmt("pty: init failed\n");
        return;
    }

    vfs_node_t dev = vfs_open("/dev");
    if (dev == NULL)
    {
        write_serial_fmt("pty: /dev not ready\n");
        return;
    }

    vfs_node_t ptmx = vfs_do_search(dev, "ptmx");
    if (ptmx == NULL) ptmx = vfs_node_alloc(dev, "ptmx");
    if (ptmx != NULL)
    {
        ptmx->type   = file_ptmx;
        ptmx->fsid   = ptmx_fsid;
        ptmx->handle = NULL;
        ptmx->mode   = 0666;
        ptmx->size   = (uint64_t)-1;
    }

    vfs_mkdir("/dev/pts");
    pts_root = vfs_open("/dev/pts");
    if (pts_root != NULL)
    {
        pts_root->type = file_dir;
    }

    vfs_close(dev);
    write_serial_fmt("pty: initialized\n");
}
