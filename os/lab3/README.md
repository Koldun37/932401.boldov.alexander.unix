# Практическая работа №3 «Модуль для ядра Linux»

Загружаемый модуль ядра Linux (`tsulab.ko`), который выводит сообщения в журнал ядра при загрузке и выгрузке и создаёт виртуальный файл `/proc/tsulab` с вычисляемым значением.

## Файлы
* `tsulab.c` — исходный код модуля ядра;
* `Makefile` — сценарий сборки модуля через `kbuild`;
* `README.md` — описание модуля, инструкция по сборке и проверке.

## Функциональность
* При загрузке (`insmod tsulab.ko`) создаётся файл `/proc/tsulab` с правами `0444` и в журнал ядра (`dmesg`) выводится строка `Welcome to the Tomsk State University`.
* При чтении `/proc/tsulab` динамически вычисляется время до ближайшего Нового года по томскому времени (`UTC+7`) в секундах и в формате `дни чч:мм:сс`; данные передаются в пространство пользователя через `copy_to_user()` с обработкой смещения `*offset`.
* Предусмотрена совместимость с ядрами Linux 5.6+ (`struct proc_ops`) и более ранними версиями (`struct file_operations`).
* При выгрузке (`rmmod tsulab`) файл `/proc/tsulab` удаляется функцией `proc_remove()`, а в `dmesg` выводится строка `Tomsk State University forever!`.

## Установка зависимостей и сборка (Ubuntu / Debian)

```sh
sudo apt update
sudo apt install -y build-essential kmod linux-headers-$(uname -r)
make
```

## Загрузка, проверка и выгрузка

```sh
sudo insmod tsulab.ko
lsmod | grep tsulab
cat /proc/tsulab
sleep 2
cat /proc/tsulab
sudo rmmod tsulab
sudo dmesg | tail -n 10
```

Очистка файлов сборки:

```sh
make clean
```
