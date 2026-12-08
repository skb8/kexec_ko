# kexec_ko

Экспериментальный ARM64 LKM для iQOO Neo10 V2425A (PD2425, SM8650) со стоковым ядром `6.1.145-android14-11-maybe-dirty`. `/dev/kexec_ko` позволяет проверить ABI модуля и подготовить ARM64 `Image` в памяти ядра. Устройство доступно процессам с `CAP_SYS_BOOT` и разрешением SELinux на соответствующие ioctl.

`GET_INFO` возвращает версию ABI, размер страницы ядра в виде сдвига и количество онлайн-CPU. `INSPECT_IMAGE` принимает 64 байта заголовка и длину файла, проверяет little-endian ARM64 magic и поля размещения, затем возвращает `text_offset`, `image_size`, флаги, размер страницы образа и минимальный объём памяти для самого `Image`.

`STAGE_IMAGE` принимает открытый на чтение файловый дескриптор, читает обычный файл в память через `kernel_read_file_from_fd` с `READING_KEXEC_IMAGE` и проверяет заголовок. Такой способ чтения задействует штатные LSM hooks. Лимит файла и заявленного объёма под `Image` составляет 128 МиБ. Модуль хранит один образ. При неудачной замене предыдущий образ остаётся доступен, `GET_STAGED` возвращает его размеры, а `DISCARD_IMAGE` и выгрузка освобождают память. Параллельная операция staging может вернуть `EBUSY`.

## Сборка

`KDIR` указывает на подготовленное дерево сборки ARM64 с конфигурацией целевого ядра и совместимым `Module.symvers`. `modules_prepare` подготавливает заголовки. При `CONFIG_MODVERSIONS=y` таблица CRC символов нужна отдельно. Для текущей цели сверяйте импорты с активным `boot_b` телефона.

Для первой сборки за основу взят тег `android14-6.1.145_r00`. У проверенного ядра vivo и загруженного `arm_smmu.ko` в `vermagic` есть суффикс `vivo`. При сборке на подготовленных заголовках публичного ACK параметр `VIVO_VERMAGIC=1` добавляет этот суффикс. Из SDK vivo формат берётся напрямую. В обоих случаях нужны совпадающие CRC и layout. [Исходники ACK 6.1.145](https://android.googlesource.com/kernel/common/+/refs/tags/android14-6.1.145_r00)

```sh
make module KDIR=/path/to/kernel/out ARCH=arm64 LLVM=1 VIVO_VERMAGIC=1
make tools HOSTCC=cc HOSTLDFLAGS=-static
```

Для запуска на телефоне CLI должен быть собран для AArch64. Команда `inspect` принимает распакованный ARM64 `Image` из загрузочного образа.

```sh
ksud insmod /path/to/kexec_ko.ko
/path/to/kexec-ko status
/path/to/kexec-ko inspect /path/to/Image
/path/to/kexec-ko stage /path/to/Image
/path/to/kexec-ko status
/path/to/kexec-ko discard
rmmod kexec_ko
```

Проверяемый stock `Image` семейства V2425A имеет `text_offset=0`, `image_size=39518208`, флаги `0xa` и длину файла `37837312`. Ожидаемый минимальный объём для `Image` — `39518208` байт. При размещении потребуются выравнивание по контракту ARM64 и свободное место также для DTB, initrd и кода перехода. [Контракт загрузки ARM64](https://docs.kernel.org/6.1/arm64/booting.html)

На V2425A проверены загрузка через `ksud`, staging активного `Image`, сохранение предыдущего образа при ошибке, повторный `discard` и выгрузка с подготовленным образом. Модуль использует экспорт `kernel_read_file_from_fd` из проверенного стокового ядра. При переносе на другую прошивку сверяйте наличие экспорта и его CRC.

## Следующий этап порта

Сверить карту RAM с живым FDT и исключить области firmware, гипервизора и активного DMA. На V2425A адрес `0x80080000`, заданный по умолчанию в `kexec_mod`, попадает в Gunyah `no-map`. Затем проверить остановку DMA до выключения SMMU, штатный CPU hotplug через PSCI/SMC и доступный уровень исключений. На проверенной прошивке `ramoops` обслуживает только `pmsg`, поэтому для теста перехода нужен отдельный канал раннего вывода. [Исходный прототип kexec_mod](https://github.com/sarabpal-dev/kexec_mod/tree/2ae3b6237dacc0119b16f8fbcb5d14f6bd99909e)
