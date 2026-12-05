# Компилятор, стандарт языка и флаги можно переопределить при вызове make.
CC = gcc
CSTD ?= c2x
CPPFLAGS += -D_POSIX_C_SOURCE=200809L
CFLAGS ?= -Wall -Wextra -Wpedantic
LDFLAGS ?=

# Отдельно именуем исполняемый файл и каждую собираемую программу тестов.
TARGET = mysh
TEST_TARGET = tests/lexer_test
PARSER_TEST_TARGET = tests/parser_test
JOBS_TEST_TARGET = tests/jobs_test
JOB_CONTROL_TEST_TARGET = tests/job_control_test
# Обычная цель запускает модульные проверки и исполнитель без интерактивного псевдотерминала.
TEST_TARGETS_C = $(TEST_TARGET) $(PARSER_TEST_TARGET) \
	$(JOBS_TEST_TARGET)

# Перечень модулей приложения задаёт объектные файлы и автоматически созданные зависимости.
SRC = src/main.c src/lexer.c src/token.c src/ast.c src/parser.c src/jobs.c \
	src/state.c src/redir.c src/signals.c src/builtins.c src/execute.c \
	src/line_editor.c src/word.c
OBJ = $(SRC:.c=.o)
DEP = $(OBJ:.o=.d)

# По умолчанию собирается только оболочка.
all: $(TARGET)

# Связываем объектные файлы всех модулей в итоговую программу.
$(TARGET): $(OBJ)
	$(CC) $(LDFLAGS) $(OBJ) -o $@

# Для каждого исходника создаём объект и файл зависимостей от заголовков.
src/%.o: src/%.c
	$(CC) $(CPPFLAGS) -std=$(CSTD) $(CFLAGS) -MMD -MP -c $< -o $@

# Лексерный тест связывается только с кодом лексера и общими токенами/словами.
$(TEST_TARGET): tests/lexer_test.c src/lexer.c src/lexer.h src/token.c \
	src/token.h src/word.c src/word.h
	$(CC) $(CPPFLAGS) -std=$(CSTD) $(CFLAGS) -Isrc tests/lexer_test.c \
		src/lexer.c src/token.c src/word.c $(LDFLAGS) -o $@

# Парсерный тест собирает лексер, AST и парсер как отдельное тестовое приложение.
$(PARSER_TEST_TARGET): tests/parser_test.c src/parser.c src/parser.h \
	src/ast.c src/ast.h src/lexer.c src/lexer.h src/token.c src/token.h \
	src/word.c src/word.h
	$(CC) $(CPPFLAGS) -std=$(CSTD) $(CFLAGS) -Isrc tests/parser_test.c \
		src/parser.c src/ast.c src/lexer.c src/token.c src/word.c \
		$(LDFLAGS) -o $@

# Модульный тест заданий проверяет модель процессов без запуска интерактивной оболочки.
$(JOBS_TEST_TARGET): tests/jobs_test.c src/jobs.c src/jobs.h \
	src/state.c src/state.h
	$(CC) $(CPPFLAGS) -std=$(CSTD) $(CFLAGS) -Isrc tests/jobs_test.c \
		src/jobs.c src/state.c $(LDFLAGS) -o $@

# PTY-тест является самостоятельным управляющим процессом и запускает mysh отдельно.
$(JOB_CONTROL_TEST_TARGET): tests/job_control_test.c
	$(CC) $(CPPFLAGS) -std=$(CSTD) $(CFLAGS) $< $(LDFLAGS) -o $@

# Обычная цель остаётся пригодной для сред без управляющего терминала.
test: $(TARGET) $(TEST_TARGETS_C)
	./$(TEST_TARGET)
	./$(PARSER_TEST_TARGET)
	./$(JOBS_TEST_TARGET)
	sh tests/execute_test.sh

# Интерактивные проверки job control запускаются явно и требуют POSIX PTY/Linux procfs.
test-pty: $(TARGET) $(JOB_CONTROL_TEST_TARGET)
	./$(JOB_CONTROL_TEST_TARGET) ./$(TARGET)

# Отладочная конфигурация пересобирает приложение и все тестовые программы с санитайзерами.
debug:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -g -fsanitize=address,undefined" \
		LDFLAGS="$(LDFLAGS) -fsanitize=address,undefined" \
		all $(TEST_TARGETS_C) $(JOB_CONTROL_TEST_TARGET)

# Короткая проверка Valgrind остаётся отдельной необязательной целью.
memcheck: all
	@command -v valgrind >/dev/null 2>&1 || { \
		echo "valgrind is not installed" >&2; exit 127; }
	valgrind --error-exitcode=1 --leak-check=full --show-leak-kinds=all \
		./$(TARGET) -c 'echo memory-check; false; echo status-check'

# Отсутствующие файлы зависимостей игнорируются при первой сборке.
-include $(DEP)

# Удаляем все создаваемые приложением и тестами артефакты.
clean:
	rm -f $(TARGET) $(TEST_TARGET) $(PARSER_TEST_TARGET) $(JOBS_TEST_TARGET) \
		$(JOB_CONTROL_TEST_TARGET) $(OBJ) $(DEP)

.PHONY: all debug clean test test-pty memcheck
