all: version-1.exe inode-copy-1.exe getcwdux-1.exe isatty-1.exe codeset-3.exe

%.exe: %.c
	gcc -g -Zomf -Zmap -o $@ $^

clean:
	rm -rf *.exe *.dll *.map
