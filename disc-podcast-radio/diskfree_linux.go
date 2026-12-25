//go:build linux

package main

import "syscall"

func freeSpaceBytes(dir string) (uint64, bool, error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(dir, &st); err != nil {
		return 0, false, err
	}
	if st.Bsize <= 0 {
		return 0, false, nil
	}
	return st.Bavail * uint64(st.Bsize), true, nil
}
