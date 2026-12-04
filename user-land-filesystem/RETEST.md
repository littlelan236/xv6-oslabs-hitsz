Run in WSL from this directory:

    cmake -S fs/newfs -B fs/newfs/build
    cmake --build fs/newfs/build
    mkdir -p fs/newfs/tests/mnt driver/user_ddriver/bin
    ln -sf ../../../driver/ddriver.sh driver/user_ddriver/bin/ddriver
    export PATH="$PWD/driver/user_ddriver/bin:$PATH" DDRIVER_TYPE=u TERM=xterm
    bash fs/newfs/tests/main.sh 4
    (cd fs/demo/tests && bash test.sh)

Tests erase ~/ddriver (the lab virtual disk). They do not require sudo.
