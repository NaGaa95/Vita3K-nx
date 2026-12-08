// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

// malloc has one lock for the whole process on the Switch, handed over from thread to thread: threads that allocate a lot
// spend their time asleep. A private heap is used by one thread at a time and has no lock.
#ifdef __SWITCH__

namespace private_heap {

struct Heap;

// null when there are too many
Heap *take();
// the heap can be taken again, its live allocations stay valid
void give_back(Heap *heap);

// Makes this thread allocate from the heap, or from malloc if null, and returns the previous one. Any thread can free.
Heap *use(Heap *heap);

// Lets unused memory serve for any size again, or go back to malloc. Only for the thread that uses the heap.
void trim(Heap *heap, bool to_malloc);

class ThreadHeap {
public:
    ThreadHeap()
        : heap(take())
        , previous(use(heap)) {}
    ~ThreadHeap() {
        use(previous);
        give_back(heap);
    }
    ThreadHeap(const ThreadHeap &) = delete;
    ThreadHeap &operator=(const ThreadHeap &) = delete;

    void trim(bool to_malloc) { private_heap::trim(heap, to_malloc); }

private:
    Heap *const heap;
    Heap *const previous;
};

} // namespace private_heap

#endif
