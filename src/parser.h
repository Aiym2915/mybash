#ifndef PARSER_H
#define PARSER_H

/* Объявляет состояние рекурсивного парсера и функции работы с AST. */

#include "ast.h"

#define PARSER_MAX_NESTING 256U /* Ограничивает рекурсию на вложенных подоболочках. */

typedef struct {
    const Token *tokens;        /* Токены, которые разбирает парсер. */
    int position;               /* Индекс текущего токена. */
    const char *error;          /* Текст первой обнаруженной ошибки. */
    unsigned int nesting_depth; /* Текущая глубина вложенных подоболочек. */
    size_t heredoc_count;       /* Число here-document в разобранном дереве. */
} Parser;
/* Разбирает массив токенов по грамматике оболочки и строит AST. */
ASTNode *parse_tokens(Parser *parser);
/* Печатает дерево AST с отступами для диагностического режима. */
void ast_dump(const ASTNode *node, int depth);
#endif
