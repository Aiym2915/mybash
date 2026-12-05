#!/bin/sh
# Запускает регрессионные проверки исполнителя и собирает все ошибки до общего итога.
set -eu

# Разрешаем переопределить исполняемый файл и создаём каталог для временных данных.
mysh=${MYSH:-./mysh}
tmpdir=$(mktemp -d)
trap 'rm -rf "$tmpdir"' EXIT HUP INT TERM
failures=0

# Проверяем, что неподдерживаемые расширения вокруг $? отвергаются самим лексером.
for unsupported_status_word in '$?*' '$?$1' '$?`'; do
    status=0
    $mysh -c "$unsupported_status_word" \
        >"$tmpdir/unsupported-status.stdout" \
        2>"$tmpdir/unsupported-status.stderr" || status=$?
    if [ "$status" -ne 2 ] \
        || ! grep -q 'unsupported shell construct' \
            "$tmpdir/unsupported-status.stderr"; then
        printf 'FAIL unsupported_status_word <%s>: expected lexer status 2, got %s\n' \
            "$unsupported_status_word" "$status" >&2
        failures=$((failures + 1))
    fi
done

# Общая проверка команды сравнивает stdout и код завершения с ожидаемыми значениями.
check_output() {
    name=$1
    expected=$2
    command=$3
    status=0
    actual=$($mysh -c "$command") || status=$?
    if [ "$actual" != "$expected" ] || [ "$status" -ne 0 ]; then
        printf 'FAIL %s: expected <%s> status 0, got <%s> status %s\n' \
            "$name" "$expected" "$actual" "$status" >&2
        failures=$((failures + 1))
    fi
}

# Проверяем продолжение составных команд, перенос строки и статус подоболочки.
check_output subshell_continues after '(true; echo after)'
expected=$(printf 'a\nb')
check_output pipeline_subshell_continues "$expected" 'echo a | (cat; echo b)'
continued_pipeline=$(printf 'echo pipe |\ncat\n' | $mysh)
if [ "$continued_pipeline" != 'pipe' ]; then
    printf 'FAIL continued_pipeline_line: expected <pipe>, got <%s>\n' \
        "$continued_pipeline" >&2
    failures=$((failures + 1))
fi
continued_and=$(printf 'true &&\necho and-ok\n' | $mysh)
if [ "$continued_and" != 'and-ok' ]; then
    printf 'FAIL continued_and_line: expected <and-ok>, got <%s>\n' \
        "$continued_and" >&2
    failures=$((failures + 1))
fi
continued_or=$(printf 'false ||\necho or-ok\n' | $mysh)
if [ "$continued_or" != 'or-ok' ]; then
    printf 'FAIL continued_or_line: expected <or-ok>, got <%s>\n' \
        "$continued_or" >&2
    failures=$((failures + 1))
fi
# Фоновый составной список должен выполнить внутреннее условие и дождаться его через wait.
background_output=$($mysh -c 'true && echo y & wait')
case "$background_output" in
    *y*) ;;
    *)
        printf 'FAIL background_list_continues: output did not contain y: <%s>\n' \
            "$background_output" >&2
        failures=$((failures + 1))
        ;;
esac

background_launch_status=0
background_launch_output=$($mysh -c 'true & wait') || background_launch_status=$?
case "$background_launch_output" in
    "[1] "[0-9]*)
        if [ "$background_launch_status" -ne 0 ]; then
            printf 'FAIL wait_without_arguments: expected status 0, got %s\n' \
                "$background_launch_status" >&2
            failures=$((failures + 1))
        fi
        ;;
    *)
        printf 'FAIL background_launch_notice: expected [1] pid, got <%s>\n' \
            "$background_launch_output" >&2
        failures=$((failures + 1))
        ;;
esac

# Остановка подоболочки должна вернуть статус последней выполненной команды.
status=0
$mysh -c '(true; false)' >/dev/null || status=$?
if [ "$status" -ne 1 ]; then
    printf 'FAIL subshell_last_status: expected 1, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

# Дамп AST должен показывать, что фоновой является только команда справа от ';'.
expected_ast=$(printf 'LIST\n  COMMAND a\n  BACKGROUND\n    COMMAND b')
actual_ast=$($mysh --dump-ast -c 'a; b &')
if [ "$actual_ast" != "$expected_ast" ]; then
    printf 'FAIL background_list_ast: expected <%s>, got <%s>\n' \
        "$expected_ast" "$actual_ast" >&2
    failures=$((failures + 1))
fi

# wait возвращает код задания, а для конвейера ждёт и проверяет все стадии.
status=0
$mysh -c '(sleep 0.02; exit 4) & wait %1' >"$tmpdir/wait.out" || status=$?
if [ "$status" -ne 4 ]; then
    printf 'FAIL background_wait_status: expected 4, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

pipeline_wait_output=$($mysh -c "sh -c 'sleep 0.2; echo complete > $tmpdir/pipeline-first' | true & wait %1; cat '$tmpdir/pipeline-first'")
case "$pipeline_wait_output" in
    "[1] "[0-9]*"
complete") ;;
    *)
        printf 'FAIL wait_background_pipeline: got <%s>\n' \
            "$pipeline_wait_output" >&2
        failures=$((failures + 1))
        ;;
esac

pipeline_kill_output=$($mysh -c 'sleep 20 | sleep 20 | sleep 20 & kill %1; wait %1; echo $?; jobs' 2>/dev/null)
case "$pipeline_kill_output" in
    "[1] "[0-9]*"
143") ;;
    *)
        printf 'FAIL kill_background_pipeline: expected wait status 143 and no active jobs, got <%s>\n' \
            "$pipeline_kill_output" >&2
        failures=$((failures + 1))
        ;;
esac
case "$pipeline_kill_output" in
    *Running*|*Stopped*)
        printf 'FAIL killed_pipeline_remains_active: <%s>\n' \
            "$pipeline_kill_output" >&2
        failures=$((failures + 1))
        ;;
esac

# Перенаправление внутри подоболочки не должно оставаться активным для следующей команды.
status=0
$mysh -c "(echo a > '$tmpdir/out'; echo b); cat '$tmpdir/out'" >"$tmpdir/redir.out" || status=$?
actual=$(cat "$tmpdir/redir.out" | tr '\n' ' ')
if [ "$actual" != 'b a ' ] || [ "$status" -ne 0 ]; then
    printf 'FAIL subshell_redirection_restore: expected <b a>, got <%s> status %s\n' \
        "$actual" "$status" >&2
    failures=$((failures + 1))
fi

# Проверяем изоляцию cd в подоболочке, встроенные команды в конвейере и окружение каталога.
expected_directory=$(pwd)
check_output subshell_cd_isolation "$expected_directory" '(cd /tmp); pwd'
check_output builtin_in_pipeline piped 'echo piped | cat'
check_output echo_n_pipeline 2 'echo -n hi | wc -c'

home_output=$(HOME="$tmpdir" $mysh -c 'cd; pwd')
if [ "$home_output" != "$tmpdir" ]; then
    printf 'FAIL cd_uses_home: expected <%s>, got <%s>\n' "$tmpdir" "$home_output" >&2
    failures=$((failures + 1))
fi

expected_directory=$(pwd -P)
directory_environment=$($mysh -c 'cd /tmp; printenv PWD; printenv OLDPWD')
expected_environment=$(printf '/tmp\n%s' "$expected_directory")
if [ "$directory_environment" != "$expected_environment" ]; then
    printf 'FAIL cd_updates_directory_environment: expected <%s>, got <%s>\n' \
        "$expected_environment" "$directory_environment" >&2
    failures=$((failures + 1))
fi
shell_level=$(SHLVL=0 $mysh -c 'printenv SHLVL')
if [ "$shell_level" != '1' ]; then
    printf 'FAIL shell_level_increment: expected <1>, got <%s>\n' \
        "$shell_level" >&2
    failures=$((failures + 1))
fi

# Базовые перенаправления проверяются вместе с явными номерами fd 0 и 1.
expected=$(printf 'first\nsecond')
actual=$($mysh -c "echo first > '$tmpdir/append'; echo second >> '$tmpdir/append'; cat < '$tmpdir/append'")
if [ "$actual" != "$expected" ]; then
    printf 'FAIL output_append_and_input_redirection: expected <%s>, got <%s>\n' \
        "$expected" "$actual" >&2
    failures=$((failures + 1))
fi

printf 'input-one\ninput-two\n' >"$tmpdir/numeric-input"
numeric_input=$($mysh -c "cat 0< '$tmpdir/numeric-input'")
if [ "$numeric_input" != "$(printf 'input-one\ninput-two')" ]; then
    printf 'FAIL fd_zero_input_redirection: got <%s>\n' "$numeric_input" >&2
    failures=$((failures + 1))
fi

numeric_stdout=$($mysh -c "echo fd-one 1> '$tmpdir/numeric-stdout'")
numeric_file=$(cat "$tmpdir/numeric-stdout")
if [ -n "$numeric_stdout" ] || [ "$numeric_file" != 'fd-one' ]; then
    printf 'FAIL fd_one_output_redirection: stdout <%s>, file <%s>\n' \
        "$numeric_stdout" "$numeric_file" >&2
    failures=$((failures + 1))
fi

printf 'first\n' >"$tmpdir/numeric-append"
$mysh -c "echo second 1>> '$tmpdir/numeric-append'"
numeric_append=$(cat "$tmpdir/numeric-append")
if [ "$numeric_append" != "$(printf 'first\nsecond')" ]; then
    printf 'FAIL fd_one_append_redirection: got <%s>\n' "$numeric_append" >&2
    failures=$((failures + 1))
fi

numeric_fd_zero_status=0
numeric_fd_zero_stdout=$($mysh -c "echo fd-zero 0> '$tmpdir/numeric-fd-zero'") \
    || numeric_fd_zero_status=$?
numeric_fd_zero_size=$(wc -c <"$tmpdir/numeric-fd-zero")
if [ "$numeric_fd_zero_stdout" != 'fd-zero' ] \
    || [ "$numeric_fd_zero_status" -ne 0 ] || [ "$numeric_fd_zero_size" -ne 0 ]; then
    printf 'FAIL fd_zero_output_redirection: stdout <%s>, size %s, status %s\n' \
        "$numeric_fd_zero_stdout" "$numeric_fd_zero_size" \
        "$numeric_fd_zero_status" >&2
    failures=$((failures + 1))
fi

numeric_fd_zero_append=$($mysh -c "echo fd-zero-append 0>> '$tmpdir/numeric-fd-zero-append'")
numeric_fd_zero_append_size=$(wc -c <"$tmpdir/numeric-fd-zero-append")
if [ "$numeric_fd_zero_append" != 'fd-zero-append' ] \
    || [ "$numeric_fd_zero_append_size" -ne 0 ]; then
    printf 'FAIL fd_zero_append_redirection: stdout <%s>, size %s\n' \
        "$numeric_fd_zero_append" "$numeric_fd_zero_append_size" >&2
    failures=$((failures + 1))
fi

# Неизвестные номера файловых дескрипторов должны отвергаться до запуска команды.
for unsupported_fd_redirection in '3>' '12>' '3>>' '12>>'; do
    unsupported_fd_status=0
    $mysh -c "echo must-not-run $unsupported_fd_redirection '$tmpdir/unsupported-fd'" \
        >"$tmpdir/unsupported-fd.stdout" 2>"$tmpdir/unsupported-fd.stderr" \
        || unsupported_fd_status=$?
    if [ "$unsupported_fd_status" -ne 2 ] \
        || [ -s "$tmpdir/unsupported-fd.stdout" ] \
        || [ -e "$tmpdir/unsupported-fd" ] \
        || ! grep -q 'file descriptor redirection' "$tmpdir/unsupported-fd.stderr"; then
        printf 'FAIL unsupported_fd_redirection <%s>: status %s, output <%s>\n' \
            "$unsupported_fd_redirection" "$unsupported_fd_status" \
            "$(cat "$tmpdir/unsupported-fd.stdout")" >&2
        failures=$((failures + 1))
    fi
done

# Перенаправления проверяются на месте до команды, на builtin и в исходном порядке.
actual=$($mysh -c "> '$tmpdir/before' echo before")
file_output=$(cat "$tmpdir/before")
if [ -n "$actual" ] || [ "$file_output" != 'before' ]; then
    printf 'FAIL redirection_before_command: stdout <%s>, file <%s>\n' \
        "$actual" "$file_output" >&2
    failures=$((failures + 1))
fi

$mysh -c "echo -n hi > '$tmpdir/no-newline'"
echo_n_size=$(wc -c <"$tmpdir/no-newline")
if [ "$echo_n_size" -ne 2 ]; then
    printf 'FAIL echo_n_redirection: expected 2 bytes, got %s\n' "$echo_n_size" >&2
    failures=$((failures + 1))
fi

$mysh -c "echo ordered > '$tmpdir/first' > '$tmpdir/second'"
first_size=$(wc -c <"$tmpdir/first")
second_output=$(cat "$tmpdir/second")
if [ "$first_size" -ne 0 ] || [ "$second_output" != 'ordered' ]; then
    printf 'FAIL redirections_apply_left_to_right: first <%s>, second <%s>\n' \
        "$first_size" "$second_output" >&2
    failures=$((failures + 1))
fi

# stderr отдельно перенаправляется в файл, дополняется и дублируется в текущий stdout.
status=0
$mysh -c "sh -c 'printf \"stderr-file\\\\n\" >&2' 2> '$tmpdir/stderr'" \
    >/dev/null || status=$?
stderr_output=$(cat "$tmpdir/stderr")
if [ "$stderr_output" != 'stderr-file' ] || [ "$status" -ne 0 ]; then
    printf 'FAIL stderr_to_file: expected <stderr-file>, got <%s> status %s\n' \
        "$stderr_output" "$status" >&2
    failures=$((failures + 1))
fi

$mysh -c "sh -c 'printf one >&2' 2> '$tmpdir/stderr-append'"
$mysh -c "sh -c 'printf two >&2' 2>> '$tmpdir/stderr-append'"
stderr_append=$(cat "$tmpdir/stderr-append")
if [ "$stderr_append" != 'onetwo' ]; then
    printf 'FAIL stderr_append: expected <onetwo>, got <%s>\n' \
        "$stderr_append" >&2
    failures=$((failures + 1))
fi

ordered_both=$($mysh -c "sh -c 'printf out; printf err >&2' > '$tmpdir/order-both' 2>&1")
ordered_both_file=$(cat "$tmpdir/order-both")
if [ -n "$ordered_both" ] || [ "$ordered_both_file" != 'outerr' ]; then
    printf 'FAIL redirection_stdout_then_stderr: output <%s>, file <%s>\n' \
        "$ordered_both" "$ordered_both_file" >&2
    failures=$((failures + 1))
fi

ordered_split=$($mysh -c "sh -c 'printf out; printf err >&2' 2>&1 > '$tmpdir/order-split'")
ordered_split_file=$(cat "$tmpdir/order-split")
if [ "$ordered_split" != 'err' ] || [ "$ordered_split_file" != 'out' ]; then
    printf 'FAIL redirection_stderr_then_stdout: output <%s>, file <%s>\n' \
        "$ordered_split" "$ordered_split_file" >&2
    failures=$((failures + 1))
fi

$mysh -c "sh -c 'printf out; printf err >&2' &> '$tmpdir/both-output'"
both_output=$(cat "$tmpdir/both-output")
if [ "$both_output" != 'outerr' ]; then
    printf 'FAIL combined_output_redirection: expected <outerr>, got <%s>\n' \
        "$both_output" >&2
    failures=$((failures + 1))
fi

# Here-string и here-document покрывают обычное, пустое, повторное и незавершённое тело.
here_string_output=$($mysh -c "cat <<< 'hello world'")
if [ "$here_string_output" != 'hello world' ]; then
    printf 'FAIL here_string: expected <hello world>, got <%s>\n' \
        "$here_string_output" >&2
    failures=$((failures + 1))
fi
$mysh -c "cat <<< ''" >"$tmpdir/here-string-empty"
here_string_empty_size=$(wc -c <"$tmpdir/here-string-empty")
if [ "$here_string_empty_size" -ne 1 ]; then
    printf 'FAIL empty_here_string: expected 1 byte, got %s\n' \
        "$here_string_empty_size" >&2
    failures=$((failures + 1))
fi

here_document=$(printf 'cat <<END\nHello\nWorld\nEND\n' | $mysh)
if [ "$here_document" != "$(printf 'Hello\nWorld')" ]; then
    printf 'FAIL here_document: got <%s>\n' "$here_document" >&2
    failures=$((failures + 1))
fi
here_document_command=$(printf 'cat <<END\nHello\nWorld\nEND\necho after\n')
here_document_c=$($mysh -c "$here_document_command")
if [ "$here_document_c" != "$(printf 'Hello\nWorld\nafter')" ]; then
    printf 'FAIL here_document_command_string: got <%s>\n' \
        "$here_document_c" >&2
    failures=$((failures + 1))
fi
empty_here_document=$(printf 'cat <<END\nEND\n' | $mysh)
if [ -n "$empty_here_document" ]; then
    printf 'FAIL empty_here_document: got <%s>\n' "$empty_here_document" >&2
    failures=$((failures + 1))
fi
multiple_here_documents=$(printf 'cat <<A <<B\none\nA\ntwo\nB\necho after\n' | $mysh)
if [ "$multiple_here_documents" != "$(printf 'two\nafter')" ]; then
    printf 'FAIL multiple_here_documents: got <%s>\n' \
        "$multiple_here_documents" >&2
    failures=$((failures + 1))
fi
status=0
printf 'cat <<END\nmissing terminator\n' | $mysh >/dev/null 2>&1 || status=$?
if [ "$status" -ne 2 ]; then
    printf 'FAIL here_document_eof: expected status 2, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

# Проверяем раскрытие $? в словах, именах файлов, перенаправлениях и here-вводе.
status=0
$mysh -c 'false; echo $?' >"$tmpdir/status-false" || status=$?
status_false=$(cat "$tmpdir/status-false")
if [ "$status_false" != '1' ] || [ "$status" -ne 0 ]; then
    printf 'FAIL status_after_false: expected 1, got <%s>, shell status %s\n' \
        "$status_false" "$status" >&2
    failures=$((failures + 1))
fi
status_true=$($mysh -c 'true; echo $?')
if [ "$status_true" != '0' ]; then
    printf 'FAIL status_after_true: expected <0>, got <%s>\n' "$status_true" >&2
    failures=$((failures + 1))
fi
status_multiple=$($mysh -c 'false; echo A$?B$?')
if [ "$status_multiple" != 'A1B1' ]; then
    printf 'FAIL multiple_status_expansions: expected <A1B1>, got <%s>\n' \
        "$status_multiple" >&2
    failures=$((failures + 1))
fi
status_redirect_path="$tmpdir/status-1"
status_redirect_output=$($mysh -c "false; echo redirected > \"$tmpdir/status-\$?\"; cat '$status_redirect_path'")
if [ "$status_redirect_output" != 'redirected' ]; then
    printf 'FAIL status_in_redirection_path: got <%s>\n' \
        "$status_redirect_output" >&2
    failures=$((failures + 1))
fi
status_stdin=$(printf 'false\necho $?\n' | $mysh)
if [ "$status_stdin" != '1' ]; then
    printf 'FAIL status_across_stdin_lines: expected <1>, got <%s>\n' \
        "$status_stdin" >&2
    failures=$((failures + 1))
fi
status_missing=$($mysh -c 'nosuchcommand-mysh; echo $?' 2>/dev/null)
if [ "$status_missing" != '127' ]; then
    printf 'FAIL status_after_missing_command: expected <127>, got <%s>\n' \
        "$status_missing" >&2
    failures=$((failures + 1))
fi
printf '#!/bin/sh\nexit 0\n' >"$tmpdir/non-executable"
chmod 644 "$tmpdir/non-executable"
status_exec=$($mysh -c "$tmpdir/non-executable; echo \$?" 2>/dev/null)
if [ "$status_exec" != '126' ]; then
    printf 'FAIL status_after_permission_error: expected <126>, got <%s>\n' \
        "$status_exec" >&2
    failures=$((failures + 1))
fi
signal_program="sh -c 'kill -TERM \$\$'; echo \$?"
status_signal=$($mysh -c "$signal_program" 2>/dev/null)
if [ "$status_signal" != '143' ]; then
    printf 'FAIL status_after_signal: expected <143>, got <%s>\n' \
        "$status_signal" >&2
    failures=$((failures + 1))
fi
literal_status=$($mysh -c "echo '\$?'")
if [ "$literal_status" != '$?' ]; then
    printf 'FAIL status_inside_single_quotes: expected <$?>, got <%s>\n' \
        "$literal_status" >&2
    failures=$((failures + 1))
fi
control_byte=$(printf '\035')
control_byte_command=$(printf 'echo \035')
control_byte_output=$($mysh -c "$control_byte_command")
if [ "$control_byte_output" != "$control_byte" ]; then
    printf 'FAIL control_byte_word: expected byte 0x1d, got <%s>\n' \
        "$control_byte_output" >&2
    failures=$((failures + 1))
fi
escaped_status=$($mysh -c 'false; echo \$?')
if [ "$escaped_status" != '$?' ]; then
    printf 'FAIL escaped_status_expansion: expected literal <$?>, got <%s>\n' \
        "$escaped_status" >&2
    failures=$((failures + 1))
fi
escaped_status_double_quote=$($mysh -c 'false; echo "\$?"')
if [ "$escaped_status_double_quote" != '$?' ]; then
    printf 'FAIL escaped_status_double_quotes: expected literal <$?>, got <%s>\n' \
        "$escaped_status_double_quote" >&2
    failures=$((failures + 1))
fi
status_here_string=$($mysh -c 'false; cat <<< $?')
if [ "$status_here_string" != '1' ]; then
    printf 'FAIL here_string_status_expansion: expected <1>, got <%s>\n' \
        "$status_here_string" >&2
    failures=$((failures + 1))
fi

status_here_document=$(printf 'false\ncat <<END\n$?\nEND\n' | $mysh)
if [ "$status_here_document" != '1' ]; then
    printf 'FAIL here_document_status_expansion: expected <1>, got <%s>\n' \
        "$status_here_document" >&2
    failures=$((failures + 1))
fi
literal_here_document=$(printf "false\\ncat <<'END'\\n\$?\\nEND\\n" | $mysh)
if [ "$literal_here_document" != '$?' ]; then
    printf 'FAIL quoted_here_document_status: expected literal <$?>, got <%s>\n' \
        "$literal_here_document" >&2
    failures=$((failures + 1))
fi
escaped_here_document=$(printf 'false\ncat <<END\n\\$?\nEND\n' | $mysh)
if [ "$escaped_here_document" != '$?' ]; then
    printf 'FAIL escaped_here_document_status: expected literal <$?>, got <%s>\n' \
        "$escaped_here_document" >&2
    failures=$((failures + 1))
fi

# Коды ошибок команд и синтаксиса должны соответствовать контракту оболочки.
status=0
$mysh -c 'exit 3' >/dev/null || status=$?
if [ "$status" -ne 3 ]; then
    printf 'FAIL explicit_exit_status: expected 3, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi
status=0
$mysh -c 'echo hi | ;' >/dev/null 2>&1 || status=$?
if [ "$status" -ne 2 ]; then
    printf 'FAIL syntax_error_status: expected 2, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

# Проверяем, что конвейер возвращает статус последней стадии и сообщает ошибку записи встроенной команды.
status=0
$mysh -c 'false | true' >/dev/null || status=$?
if [ "$status" -ne 0 ]; then
    printf 'FAIL pipeline_uses_last_status_success: expected 0, got %s\n' \
        "$status" >&2
    failures=$((failures + 1))
fi
status=0
$mysh -c 'true | false' >/dev/null || status=$?
if [ "$status" -ne 1 ]; then
    printf 'FAIL pipeline_uses_last_status_failure: expected 1, got %s\n' \
        "$status" >&2
    failures=$((failures + 1))
fi

if [ -e /dev/full ]; then
    status=0
    $mysh -c 'echo write-error > /dev/full' >/dev/null 2>&1 || status=$?
    if [ "$status" -ne 1 ]; then
        printf 'FAIL builtin_write_error: expected status 1, got %s\n' \
            "$status" >&2
        failures=$((failures + 1))
    fi
fi

# Проверяем ошибку формата, ENOEXEC, поиск по PATH и длинный конвейер исполняемых файлов.
printf '\177ELF\000' >"$tmpdir/binary"
chmod +x "$tmpdir/binary"
status=0
$mysh -c "$tmpdir/binary" >/dev/null 2>&1 || status=$?
if [ "$status" -ne 126 ]; then
    printf 'FAIL binary_exec_format: expected 126, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

printf 'echo script-ok\n' >"$tmpdir/text-command"
chmod +x "$tmpdir/text-command"
actual=$($mysh -c "$tmpdir/text-command")
if [ "$actual" != 'script-ok' ]; then
    printf 'FAIL text_without_shebang: expected <script-ok>, got <%s>\n' "$actual" >&2
    failures=$((failures + 1))
fi

printf '#!/bin/sh\necho path-ok\n' >"$tmpdir/path-command"
chmod +x "$tmpdir/path-command"
actual=$(PATH="$tmpdir" "$mysh" -c path-command)
if [ "$actual" != 'path-ok' ]; then
    printf 'FAIL path_search: expected <path-ok>, got <%s>\n' "$actual" >&2
    failures=$((failures + 1))
fi

pipeline_stress_stages=130
long_pipeline='echo pipeline-ok'
stage=0
while [ "$stage" -lt "$pipeline_stress_stages" ]; do
    long_pipeline="true | $long_pipeline"
    stage=$((stage + 1))
done
actual=$($mysh -c "$long_pipeline")
if [ "$actual" != 'pipeline-ok' ]; then
    printf 'FAIL long_pipeline: expected <pipeline-ok>, got <%s>\n' "$actual" >&2
    failures=$((failures + 1))
fi

# Встроенные команды должны выводить справку и проверять допустимые аргументы и wait.
help_output=$($mysh -c 'help')
case "$help_output" in
    *"change the current directory"*"send a signal"*) ;;
    *)
        printf 'FAIL help_descriptions: missing builtin descriptions: <%s>\n' \
            "$help_output" >&2
        failures=$((failures + 1))
        ;;
esac

status=0
$mysh -c 'pwd extra' >/dev/null 2>&1 || status=$?
if [ "$status" -ne 2 ]; then
    printf 'FAIL pwd_arguments: expected status 2, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

status=0
$mysh -c 'false; exit' >/dev/null 2>&1 || status=$?
if [ "$status" -ne 1 ]; then
    printf 'FAIL exit_uses_previous_list_status: expected 1, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

status=0
$mysh -c 'false || exit' >/dev/null 2>&1 || status=$?
if [ "$status" -ne 1 ]; then
    printf 'FAIL exit_uses_previous_or_status: expected 1, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

# Проверяем динамический размер ввода, список сигналов и запрет управления заданиями без терминала.
long_command=$(awk 'BEGIN { printf "echo "; for (i = 0; i < 70000; i++) printf "a" }')
long_output=$($mysh -c "$long_command")
if [ "${#long_output}" -ne 70000 ]; then
    printf 'FAIL dynamic_command_input: expected 70000 bytes, got %s\n' \
        "${#long_output}" >&2
    failures=$((failures + 1))
fi
long_stdin_output=$(awk 'BEGIN { printf "echo "; for (i = 0; i < 200000; i++) printf "b"; printf "\n" }' | $mysh)
if [ "${#long_stdin_output}" -ne 200000 ]; then
    printf 'FAIL dynamic_stdin_input: expected 200000 bytes, got %s\n' \
        "${#long_stdin_output}" >&2
    failures=$((failures + 1))
fi

status=0
$mysh -c 'wait abc' >/dev/null 2>&1 || status=$?
if [ "$status" -ne 1 ]; then
    printf 'FAIL wait_invalid_pid: expected status 1, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

signal_list=$($mysh -c 'kill -l')
case "$signal_list" in
    *TERM*) ;;
    *)
        printf 'FAIL kill_list: expected TERM in output, got <%s>\n' \
            "$signal_list" >&2
        failures=$((failures + 1))
        ;;
esac
signal_term=$($mysh -c 'kill -l TERM')
if [ "$signal_term" != '15' ]; then
    printf 'FAIL kill_list_name: expected <15>, got <%s>\n' "$signal_term" >&2
    failures=$((failures + 1))
fi

for builtin in fg bg; do
    status=0
    output=$($mysh -c "$builtin" 2>&1) || status=$?
    case "$output" in
        *"job control is not available"*) ;;
        *)
            printf 'FAIL noninteractive_%s: missing diagnostic: <%s>\n' \
                "$builtin" "$output" >&2
            failures=$((failures + 1))
            ;;
    esac
    if [ "$status" -ne 1 ]; then
        printf 'FAIL noninteractive_%s: expected status 1, got %s\n' \
            "$builtin" "$status" >&2
        failures=$((failures + 1))
    fi
done

# Многострочные кавычки продолжаются в stdin, а EOF при незакрытой кавычке даёт ошибку.
multiline_expected=$(printf 'first\nsecond')
multiline_actual=$(printf 'echo "first\nsecond"\n' | $mysh)
if [ "$multiline_actual" != "$multiline_expected" ]; then
    printf 'FAIL multiline_double_quote: expected <%s>, got <%s>\n' \
        "$multiline_expected" "$multiline_actual" >&2
    failures=$((failures + 1))
fi

multiline_actual=$(printf "echo 'first\nsecond'\n" | $mysh)
if [ "$multiline_actual" != "$multiline_expected" ]; then
    printf 'FAIL multiline_single_quote: expected <%s>, got <%s>\n' \
        "$multiline_expected" "$multiline_actual" >&2
    failures=$((failures + 1))
fi

status=0
printf 'echo "unfinished\n' | $mysh >/dev/null 2>&1 || status=$?
if [ "$status" -ne 2 ]; then
    printf 'FAIL unclosed_quote_eof: expected status 2, got %s\n' "$status" >&2
    failures=$((failures + 1))
fi

comment_output=$(printf 'echo a # "comment\necho b\n' | $mysh)
if [ "$comment_output" != "$(printf 'a\nb')" ]; then
    printf 'FAIL comment_quote_continuation: got <%s>\n' "$comment_output" >&2
    failures=$((failures + 1))
fi

# Таблично перебираем доступные имена и номера сигналов, включая формы с SIG и разным регистром.
signal_names='HUP INT QUIT ILL ABRT FPE KILL SEGV PIPE ALRM TERM USR1 USR2 CHLD CONT STOP TSTP TTIN TTOU'
platform_signal_names='BUS TRAP URG XCPU XFSZ VTALRM PROF WINCH IO POLL SYS PWR STKFLT IOT CLD'
for signal_name in $signal_names $platform_signal_names SIGTERM sigterm; do
    status=0
    output=$($mysh -c "kill -s $signal_name 2147483647" 2>&1) || status=$?
    invalid_signal=0
    case "$output" in
        *"invalid signal"*) invalid_signal=1 ;;
    esac
    if [ "$status" -ne 1 ] || [ "$invalid_signal" -ne 0 ]; then
        printf 'FAIL kill_signal_name_%s: expected valid signal and missing PID, got status %s: <%s>\n' \
            "$signal_name" "$status" "$output" >&2
        failures=$((failures + 1))
        break
    fi
done

signal_number=0
while [ "$signal_number" -le 64 ]; do
    status=0
    output=$($mysh -c "kill -$signal_number 2147483647" 2>&1) || status=$?
    if [ "$status" -ne 1 ]; then
        printf 'FAIL kill_signal_number_%s: expected valid signal and missing PID, got status %s: <%s>\n' \
            "$signal_number" "$status" "$output" >&2
        failures=$((failures + 1))
        break
    fi
    signal_number=$((signal_number + 1))
done

status=0
$mysh -c 'kill -65 2147483647' >/dev/null 2>&1 || status=$?
if [ "$status" -ne 2 ]; then
    printf 'FAIL kill_signal_number_out_of_range: expected status 2, got %s\n' \
        "$status" >&2
    failures=$((failures + 1))
fi

if [ "$failures" -eq 0 ]; then
    printf 'executor: all regression checks passed\n'
    exit 0
fi
printf 'executor: %s regression checks failed\n' "$failures" >&2
exit 1
