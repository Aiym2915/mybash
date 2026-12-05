/* Освобождает дерево AST и все строки, метаданные и перенаправления в его узлах. */
#include "ast.h"

#include <stdlib.h>

/* Освобождает связанный список перенаправлений и принадлежащие ему строки. */
static void redirection_free(Redirection *redirection)
{
    while (redirection != NULL) {
        /* Сохраняем следующий элемент до освобождения текущей записи. */
        Redirection *next = redirection->next;

        /* Строки и метаданные принадлежат записи перенаправления. */
        free(redirection->filename);
        word_metadata_free(&redirection->filename_metadata);
        free(redirection->here_document);
        word_metadata_free(&redirection->here_document_metadata);
        free(redirection);

        redirection = next;
    }
}

/* Рекурсивно освобождает поддеревья и данные согласно типу каждого узла. */
void ast_free(ASTNode *node)
{
    /* Функция безопасна для NULL, что упрощает очистку частично построенного AST. */
    if (node == NULL) {
        return;
    }

    /* Состав активных данных union зависит от типа узла дерева. */
    switch (node->type) {
        case AST_COMMAND:
            /* Каждая строка аргумента и её метаданные имеют отдельное владение. */
            for (int i = 0; i < node->data.command.argc; i++) {
                free(node->data.command.argv[i]);
                if (node->data.command.argv_metadata != NULL)
                    word_metadata_free(&node->data.command.argv_metadata[i]);
            }
            free(node->data.command.argv);
            free(node->data.command.argv_metadata);
            /* Перенаправления принадлежат команде и освобождаются вместе с аргументами. */
            redirection_free(node->data.command.redirections);
            break;

        case AST_PIPELINE:
        case AST_AND:
        case AST_OR:
        case AST_LIST:
            /* Бинарные узлы владеют обоими дочерними поддеревьями. */
            ast_free(node->data.binary.left);
            ast_free(node->data.binary.right);
            break;

        case AST_BACKGROUND:
            /* Фоновый узел содержит только один дочерний узел. */
            ast_free(node->data.unary.child);
            break;

        case AST_SUBSHELL:
            /* Подоболочка владеет дочерним деревом и отдельным списком редиректов. */
            ast_free(node->data.unary.child);
            redirection_free(node->data.unary.redirections);
            break;
    }

    free(node);
}
