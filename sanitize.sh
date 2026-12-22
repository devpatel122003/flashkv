set -eu
for mode in address,undefined thread; do
 g++ -std=c++20 -g -O1 -pthread -fsanitize=$mode -fno-omit-frame-pointer tests.cpp store.cpp -lz -o build/san
 (cd build && ./san)
 echo "$mode passed"
done
