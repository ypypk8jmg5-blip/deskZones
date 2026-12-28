#!/bin/sh
# SFTP 통신 시험. 임시 폴더만 만들고 끝나면 지운다.
set -e
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'chmod 700 "$tmp/data/locked" 2>/dev/null; rm -rf "$tmp"' EXIT
server=${SFTP_SERVER:-/usr/libexec/sftp-server}
[ -x "$server" ] || server=/usr/lib/openssh/sftp-server
mkdir -p "$tmp/data/sub" "$tmp/data/many" "$tmp/data/locked"
head -c 7000001 /dev/urandom > "$tmp/data/big.bin"
: > "$tmp/data/empty"
: > "$tmp/data/한글 이름.txt"
ln -s sub "$tmp/data/dirlink"; ln -s big.bin "$tmp/data/filelink"; ln -s nowhere "$tmp/data/broken"
(cd "$tmp/data/many" && seq 1500 | xargs touch)
chmod 000 "$tmp/data/locked"
c++ -std=c++17 -g -Wall -Wextra -fsanitize=address,undefined "$here/sftp_test.cpp" "$here/../src/sftp.cpp" -o "$tmp/test"
"$tmp/test" "$server" "$tmp/data"
c++ -std=c++17 -g -Wall -Wextra -fsanitize=address,undefined "$here/layout_test.cpp" -o "$tmp/layout"
"$tmp/layout"
