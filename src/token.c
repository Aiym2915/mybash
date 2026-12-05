/* Возвращает диагностические имена токенов и освобождает их память. */
#include "token.h"

#include <stdlib.h>

/* Преобразует код типа токена в имя для диагностического вывода. */
const char *token_type_name(TokenType type)
{
    switch (type) {
        case TOKEN_WORD:      return "WORD";
        case TOKEN_PIPE:      return "PIPE";
        case TOKEN_AMP:       return "AMP";
        case TOKEN_SEMICOLON: return "SEMICOLON";
        case TOKEN_AND:       return "AND";
        case TOKEN_OR:        return "OR";
        case TOKEN_LPAREN:    return "LPAREN";
        case TOKEN_RPAREN:    return "RPAREN";
        case TOKEN_INPUT:     return "INPUT";
        case TOKEN_OUTPUT:    return "OUTPUT";
        case TOKEN_APPEND:    return "APPEND";
        case TOKEN_ERR_OUTPUT:return "ERR_OUTPUT";
        case TOKEN_ERR_APPEND:return "ERR_APPEND";
        case TOKEN_ERR_TO_OUT:return "ERR_TO_OUT";
        case TOKEN_BOTH_OUTPUT:return "BOTH_OUTPUT";
        case TOKEN_HERE_STRING:return "HERE_STRING";
        case TOKEN_HERE_DOCUMENT:return "HERE_DOCUMENT";
        case TOKEN_END:       return "END";
    }

    /* Неизвестное значение перечисления не должно приводить к неопределённому поведению. */
    return "UNKNOWN";
}

/* Освобождает значение и метаданные одного токена. */
void token_free(Token *token)
{
    if (token == NULL) {
        return;
    }

    /* Текст слова принадлежит токену и освобождается вместе с его метаданными. */
    free(token->value);
    /* Обнуляем указатель, чтобы повторная очистка не освободила его снова. */
    token->value = NULL;
    word_metadata_free(&token->metadata);
}

/* Освобождает каждый элемент массива токенов и сам массив. */
void token_array_free(Token *tokens, int count)
{
    /* NULL означает, что лексер не успел выделить массив токенов. */
    if (tokens == NULL) {
        return;
    }

    for (int i = 0; i < count; i++) {
        token_free(&tokens[i]);
    }

    free(tokens);
}
