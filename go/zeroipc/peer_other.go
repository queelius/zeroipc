//go:build !linux

package zeroipc

// peer needs a shared-memory backend; see peer_linux.go.
type peer struct{ number uint32 }

func (p *peer) gone(uint32) bool { return false }
