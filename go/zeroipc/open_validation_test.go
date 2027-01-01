package zeroipc

import (
	"encoding/binary"
	"fmt"
	"os"
	"testing"
)

// Open paths must trust the creator's shared-memory metadata, and reject it
// when it cannot describe a valid layout (uninitialised or corrupt headers).

func openValidationName(t *testing.T) string {
	name := fmt.Sprintf("/test_go_openval_%d", os.Getpid())
	UnlinkName(name)
	t.Cleanup(func() { UnlinkName(name) })
	return name
}

func TestOpenAdoptsCreatorMaxEntries(t *testing.T) {
	name := openValidationName(t)
	creator, err := NewMemory(name, 64*1024, 4)
	if err != nil {
		t.Fatal(err)
	}
	defer creator.Close()
	victim, err := creator.Allocate("victim", 64)
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 64; i++ {
		creator.Data()[victim+i] = 0xAA
	}

	// An opener asking for 64 entries must not add entries past the end of
	// the 4-entry table, on top of the first structure's data.
	opener, err := OpenMemory(name, 64)
	if err != nil {
		t.Fatal(err)
	}
	defer opener.Close()
	if got := opener.Table().MaxEntries(); got != 4 {
		t.Fatalf("opener MaxEntries = %d, want 4", got)
	}
	for i := 1; i < 4; i++ {
		if _, err := opener.Allocate(fmt.Sprintf("e%d", i), 8); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := opener.Allocate("overflow", 8); err == nil {
		t.Fatal("allocating past a full table succeeded")
	}
	for i := 0; i < 64; i++ {
		if b := creator.Data()[victim+i]; b != 0xAA {
			t.Fatalf("victim byte %d overwritten: %#x", i, b)
		}
	}
}

func TestOpenRejectsHeaderLargerThanMapping(t *testing.T) {
	name := openValidationName(t)
	creator, err := NewMemory(name, 64*1024, 64)
	if err != nil {
		t.Fatal(err)
	}
	defer creator.Close()
	binary.LittleEndian.PutUint64(creator.Data()[16:], 1<<40) // memory_size

	if m, err := OpenMemory(name, 64); err == nil {
		m.Close()
		t.Fatal("OpenMemory accepted a header larger than the mapping")
	}
}

func TestOpenRejectsNonTableSegment(t *testing.T) {
	name := openValidationName(t)
	creator, err := NewMemory(name, 64*1024, 64)
	if err != nil {
		t.Fatal(err)
	}
	defer creator.Close()
	binary.LittleEndian.PutUint32(creator.Data()[0:], 0xDEADBEEF) // magic

	// Must return an error, not panic.
	if m, err := OpenMemory(name, 64); err == nil {
		m.Close()
		t.Fatal("OpenMemory accepted a bad magic number")
	}
}

func TestQueueOpenRejectsBadCapacity(t *testing.T) {
	for _, capacity := range []uint32{0, 1024} { // zero; too big for 64 bytes
		t.Run(fmt.Sprint(capacity), func(t *testing.T) {
			name := openValidationName(t)
			mem, err := NewMemory(name, 64*1024, 64)
			if err != nil {
				t.Fatal(err)
			}
			defer mem.Close()
			off, err := mem.Allocate("raw", 64)
			if err != nil {
				t.Fatal(err)
			}
			d := mem.Data()[off:]
			binary.LittleEndian.PutUint32(d[8:], capacity)
			binary.LittleEndian.PutUint32(d[12:], 4)

			if _, err := OpenQueue[int32](mem, "raw"); err == nil {
				t.Fatalf("OpenQueue accepted capacity %d in a 64-byte entry", capacity)
			}
		})
	}
}

func TestStackOpenRejectsLayoutLargerThanEntry(t *testing.T) {
	name := openValidationName(t)
	mem, err := NewMemory(name, 64*1024, 64)
	if err != nil {
		t.Fatal(err)
	}
	defer mem.Close()
	off, err := mem.Allocate("raw", 64)
	if err != nil {
		t.Fatal(err)
	}
	d := mem.Data()[off:]
	binary.LittleEndian.PutUint32(d[16:], 1024) // capacity (32-byte v3 header)
	binary.LittleEndian.PutUint32(d[20:], 4)    // elem_size

	if _, err := OpenStack[int32](mem, "raw"); err == nil {
		t.Fatal("OpenStack accepted capacity 1024 in a 64-byte entry")
	}
	binary.LittleEndian.PutUint32(d[16:], 0)
	if _, err := OpenStack[int32](mem, "raw"); err == nil {
		t.Fatal("OpenStack accepted capacity 0")
	}
	binary.LittleEndian.PutUint32(d[16:], 4) // 32 + 16 + 16 = 64: fits exactly
	if _, err := OpenStack[int32](mem, "raw"); err != nil {
		t.Fatalf("OpenStack rejected a layout that fits: %v", err)
	}
}
