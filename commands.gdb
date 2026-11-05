# commands.gdb -- Lab1 xv6 启动流程调试脚本
# 用法：
#   终端 1：make qemu-gdb CPUS=1
#   终端 2：make gdb
#   在 GDB 中：source commands.gdb
#
# 目标：抓取第一个用户进程，分别打印 initcode 与 exec("/init") 之后的 init。
set pagination off
break exec
continue
p cpus[$tp]->proc->name
finish
p cpus[$tp]->proc->name
