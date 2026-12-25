//go:build !linux

package main

func freeSpaceBytes(dir string) (uint64, bool, error) {
	return 0, false, nil
}
