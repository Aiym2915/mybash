#ifndef AST_H
#define AST_H

/* Описывает узлы AST, перенаправления и правила владения их памятью. */

#include "token.h"

#include <stddef.h>

typedef enum {
    /* Узел одной простой команды с аргументами и перенаправлениями. */
    AST_COMMAND,
    /* Узел последовательного конвейера команд. */
    AST_PIPELINE,
    /* Узлы условного выполнения по коду успеха или ошибки. */
    AST_AND,
    AST_OR,
    /* Список команд, разделённых точкой с запятой. */
    AST_LIST,
    /* Фоновый запуск дочернего узла. */
    AST_BACKGROUND,
    /* Выполнение дочернего узла в подоболочке. */
    AST_SUBSHELL
} ASTNodeType;

typedef struct Redirection {
    TokenType type;                   /* Вид перенаправления из потока токенов. */
    int target_fd;                    /* Дескриптор, который будет перенаправлен. */
    int source_fd;                    /* Исходный дескриптор для дублирования. */
    int explicit_fd;                  /* Был ли номер целевого дескриптора указан явно. */
    size_t heredoc_index;             /* Порядковый номер тела here-document. */
    char *filename;                   /* Имя файла или ограничитель here-document. */
    WordMetadata filename_metadata;   /* Позиции раскрываемых участков имени. */
    char *here_document;              /* Сохранённое тело here-document. */
    WordMetadata here_document_metadata; /* Позиции раскрытия в его теле. */
    int expand_heredoc;               /* Нужно ли раскрывать поддерживаемые участки here-document. */
    struct Redirection *next;         /* Следующее перенаправление в исходном порядке. */
} Redirection;

typedef struct ASTNode ASTNode;
struct ASTNode {
    ASTNodeType type;                 /* Определяет активный элемент объединения data. */
    union {
        struct {
            char **argv;              /* Аргументы команды, включая завершающий NULL. */
            WordMetadata *argv_metadata; /* Метаданные раскрытия для каждого аргумента. */
            int argc;                 /* Число аргументов без завершающего NULL. */
            Redirection *redirections; /* Список перенаправлений команды. */
        } command;
        struct {
            ASTNode *left;            /* Левая часть бинарной операции. */
            ASTNode *right;           /* Правая часть бинарной операции. */
        } binary;
        struct {
            ASTNode *child;           /* Команда или список внутри оболочки. */
            Redirection *redirections; /* Перенаправления подоболочки. */
        } unary;
    } data;
};
/* Рекурсивно освобождает узел AST и всю принадлежащую ему память. */
void ast_free(ASTNode *node);

#endif
