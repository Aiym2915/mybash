/* Применяет файловые перенаправления, дублирование дескрипторов и here-ввод. */
#define _POSIX_C_SOURCE 200809L
#include "redir.h"
#include "word.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Закрывает временный дескриптор и сообщает пользователю об ошибке. */
static int close_redirection_fd(int fd)
{
    if (close(fd) == 0) return 0;
    fprintf(stderr, "mysh: close: %s\n", strerror(errno));
    return -1;
}

/* Открывает файл с повтором системного вызова после прерывания сигналом. */
static int open_redirection(const char *path, int flags)
{
    int fd;
    do {
        fd = open(path, flags, 0666);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

/* Дублирует файловый дескриптор с повтором после EINTR. */
static int duplicate_redirection(int fd, int target)
{
    int result;
    do {
        result = dup2(fd, target);
    } while (result < 0 && errno == EINTR);
    return result;
}

/* Записывает весь буфер, учитывая частичную запись и прерывание вызова. */
static int write_all(int fd, const char *text, size_t length)
{
    while (length != 0) {
        ssize_t written = write(fd, text, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return -1;
        text += (size_t)written;
        length -= (size_t)written;
    }
    return 0;
}

/* Создаёт анонимный временный файл для текста here-string или here-document. */
static int create_input_file(const char *text, int append_newline)
{
    /* Обычный файл не блокирует запись длинного тела, как мог бы блокировать канал. */
    char path[] = "/tmp/mysh-input-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    if (unlink(path) < 0) {
        int saved_errno = errno;
        (void)close(fd);
        errno = saved_errno;
        return -1;
    }

    size_t length = strlen(text);
    if (write_all(fd, text, length) < 0
        || (append_newline && write_all(fd, "\n", 1) < 0)) {
        int saved_errno = errno;
        (void)close(fd);
        errno = saved_errno;
        return -1;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        int saved_errno = errno;
        (void)close(fd);
        errno = saved_errno;
        return -1;
    }
    return fd;
}

/* Открывает файл назначения и связывает его с целевым дескриптором. */
static int redirect_file(const Redirection *redirection, int last_status)
{
    int flags;
    switch (redirection->type) {
        case TOKEN_INPUT:
            flags = O_RDONLY;
            break;
        case TOKEN_APPEND:
        case TOKEN_ERR_APPEND:
            flags = O_WRONLY | O_CREAT | O_APPEND;
            break;
        default:
            flags = O_WRONLY | O_CREAT | O_TRUNC;
            break;
    }

    char *path = word_expand_status(redirection->filename,
                                    &redirection->filename_metadata,
                                    last_status);
    if (path == NULL) return -1;
    int fd = open_redirection(path, flags);
    if (fd < 0) {
        fprintf(stderr, "mysh: %s: %s\n", path, strerror(errno));
        free(path);
        return -1;
    }
    free(path);

    if (duplicate_redirection(fd, redirection->target_fd) < 0) {
        fprintf(stderr, "mysh: dup2: %s\n", strerror(errno));
        (void)close_redirection_fd(fd);
        return -1;
    }
    if (redirection->type == TOKEN_BOTH_OUTPUT
        && duplicate_redirection(fd, STDERR_FILENO) < 0) {
        fprintf(stderr, "mysh: dup2 stderr: %s\n", strerror(errno));
        (void)close_redirection_fd(fd);
        return -1;
    }
    /* Целевой fd уже ссылается на файл; закрываем только временный дескриптор. */
    return close_redirection_fd(fd);
}

/* Подаёт текст here-ввода через stdin, раскрывая $? только в отмеченных местах. */
static int redirect_input_text(const Redirection *redirection, int last_status)
{
    const char *text = redirection->here_document == NULL
        ? "" : redirection->here_document;
    char *expanded = NULL;
    /* Here-string получает завершающий перевод строки, тело here-document уже сохранено. */
    int append_newline = redirection->type == TOKEN_HERE_STRING;
    if (append_newline) {
        expanded = word_expand_status(redirection->filename,
                                      &redirection->filename_metadata,
                                      last_status);
        if (expanded == NULL) return -1;
        text = expanded;
    } else if (redirection->expand_heredoc) {
        expanded = word_expand_status(text,
                                      &redirection->here_document_metadata,
                                      last_status);
        if (expanded == NULL) return -1;
        text = expanded;
    }

    int fd = create_input_file(text, append_newline);
    free(expanded);
    if (fd < 0) {
        fprintf(stderr, "mysh: here input: %s\n", strerror(errno));
        return -1;
    }
    if (duplicate_redirection(fd, redirection->target_fd) < 0) {
        fprintf(stderr, "mysh: dup2 fd %d: %s\n",
                redirection->target_fd, strerror(errno));
        (void)close_redirection_fd(fd);
        return -1;
    }
    return close_redirection_fd(fd);
}

/* Применяет перенаправления в исходном порядке, как требует семантика оболочки. */
int redir_apply(const Redirection *redirections, int last_status)
{
    /* Порядок важен: 2>&1 копирует текущее направление stdout именно в этой точке. */
    for (const Redirection *redirection = redirections;
         redirection != NULL; redirection = redirection->next) {
        if (redirection->type == TOKEN_ERR_TO_OUT) {
            /* Копия получает текущее назначение stderr и не следует будущим изменениям stdout. */
            if (duplicate_redirection(redirection->source_fd,
                                      redirection->target_fd) < 0) {
                fprintf(stderr, "mysh: dup2 stderr: %s\n", strerror(errno));
                return -1;
            }
        } else if (redirection->type == TOKEN_HERE_STRING
                   || redirection->type == TOKEN_HERE_DOCUMENT) {
            if (redirect_input_text(redirection, last_status) < 0) return -1;
        } else if (redirect_file(redirection, last_status) < 0) {
            return -1;
        }
    }
    return 0;
}
