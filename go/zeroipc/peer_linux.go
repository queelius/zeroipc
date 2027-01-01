//go:build linux

package zeroipc

import (
	"encoding/binary"
	"fmt"

	"golang.org/x/sys/unix"
)

// peer is who this process is to the others on a segment, and how it tells
// which of them are still there.
//
// Every open Memory picks a random number N and locks byte N of the segment's
// file for as long as it is open. The kernel drops the lock when the process
// ends, however it ends, and keeps it while the process is merely stopped. So
// if nobody holds byte N, whoever used the number N is gone. Process ids would
// not do: they are reused, and differ between containers.
//
// The bytes are only names for locks. Nothing is read or written there.
type peer struct {
	number   uint32 // 0: no lock to be had, so nothing of ours is ever reclaimed
	fd       int    // only for the lock
	dev, ino uint64
}

func lockOn(number uint32) unix.Flock_t {
	return unix.Flock_t{Type: unix.F_WRLCK, Whence: 0, Start: int64(number), Len: 1}
}

// join locks a number on a new open file description of the file open as fd.
func (p *peer) join(fd int) {
	var st unix.Stat_t
	var err error
	p.number = 0
	p.fd, err = unix.Open(fmt.Sprintf("/proc/self/fd/%d", fd), unix.O_RDWR|unix.O_CLOEXEC, 0)
	if err != nil || unix.Fstat(p.fd, &st) != nil {
		return
	}
	p.dev, p.ino = uint64(st.Dev), uint64(st.Ino)
	for tries := 0; tries < 8 && p.number == 0; tries++ {
		var random [4]byte
		if n, err := unix.Getrandom(random[:], 0); err != nil || n != len(random) {
			return
		}
		number := binary.LittleEndian.Uint32(random[:]) & maxPeer
		lock := lockOn(number)
		if number != 0 && unix.FcntlFlock(uintptr(p.fd), unix.F_OFD_SETLK, &lock) == nil {
			p.number = number
		}
	}
}

func (p *peer) leave() {
	if p.fd >= 0 {
		unix.Close(p.fd)
		p.fd = -1
	}
	p.number = 0
}

// gone reports whether everyone who used this number is gone. "Cannot tell"
// counts as no.
func (p *peer) gone(number uint32) bool {
	var st unix.Stat_t
	lock := lockOn(number)
	// If a program closed our descriptor behind our back, its number may now
	// belong to another file, where every lock looks free.
	return p.number != 0 && number != 0 &&
		unix.Fstat(p.fd, &st) == nil && uint64(st.Dev) == p.dev && uint64(st.Ino) == p.ino &&
		unix.FcntlFlock(uintptr(p.fd), unix.F_OFD_GETLK, &lock) == nil && lock.Type == unix.F_UNLCK
}
