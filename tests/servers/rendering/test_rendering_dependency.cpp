/**************************************************************************/
/*  test_rendering_dependency.cpp                                         */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including  */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "servers/rendering/storage/utilities.h"
#include "tests/test_macros.h"

TEST_FORCE_LINK(test_rendering_dependency)

namespace TestRenderingDependency {

struct Observer {
	int changes = 0;
	int deletions = 0;
	DependencyTracker tracker;

	Observer() {
		tracker.userdata = this;
		tracker.changed_callback = [](Dependency::DependencyChangedNotification, DependencyTracker *p_tracker) {
			static_cast<Observer *>(p_tracker->userdata)->changes++;
		};
		tracker.deleted_callback = [](const RID &, DependencyTracker *p_tracker) {
			static_cast<Observer *>(p_tracker->userdata)->deletions++;
		};
	}
};

TEST_CASE("[RenderingDependency] Shared resources, repeated links and removal from the middle") {
	Dependency a;
	Dependency b;
	Dependency c;
	Observer first;
	Observer second;
	first.tracker.update_begin();
	first.tracker.update_dependency(&a);
	first.tracker.update_dependency(&b);
	first.tracker.update_dependency(&a);
	first.tracker.update_dependency(&c);
	first.tracker.update_end();
	second.tracker.update_begin();
	second.tracker.update_dependency(&c);
	second.tracker.update_dependency(&a);
	second.tracker.update_end();

	a.changed_notify(Dependency::DEPENDENCY_CHANGED_MATERIAL);
	CHECK(first.changes == 1);
	CHECK(second.changes == 1);
	b.deleted_notify(RID());
	CHECK(first.deletions == 1);
	CHECK(second.deletions == 0);

	// The same dependency has different positions in the two trackers.
	c.deleted_notify(RID());
	CHECK(first.deletions == 2);
	CHECK(second.deletions == 1);
	first.tracker.clear();
	first.tracker.clear();
	a.changed_notify(Dependency::DEPENDENCY_CHANGED_MESH);
	CHECK(first.changes == 1);
	CHECK(second.changes == 2);
	a.deleted_notify(RID());
	CHECK(first.deletions == 2);
	CHECK(second.deletions == 2);
}

TEST_CASE("[RenderingDependency] Refresh, prune and replace links during a bulk update") {
	constexpr int count = 257;
	Dependency resources[count];
	Observer listener;
	bool linked[count] = {};
	for (int pass = 0; pass < 11; ++pass) {
		listener.tracker.update_begin();
		for (int i = count - 1; i >= 0; --i) {
			linked[i] = (i + pass) % 3 != 0;
			if (linked[i]) {
				listener.tracker.update_dependency(&resources[i]);
				listener.tracker.update_dependency(&resources[i]);
			}
		}
		listener.tracker.update_end();
		for (int i = 0; i < count; ++i) {
			listener.changes = 0;
			resources[i].changed_notify(Dependency::DEPENDENCY_CHANGED_AABB);
			CHECK(listener.changes == int(linked[i]));
		}
		// Delete resources in an order unrelated to insertion. On the
		// next pass some of the same addresses will be registered again.
		for (int i = pass; i < count; i += 5) {
			listener.deletions = 0;
			resources[i].deleted_notify(RID());
			CHECK(listener.deletions == int(linked[i]));
		}
	}
	listener.tracker.update_begin();
	listener.tracker.update_end();
	listener.deletions = 0;
	for (Dependency &resource : resources) {
		resource.deleted_notify(RID());
	}
	CHECK(listener.deletions == 0);
}

} // namespace TestRenderingDependency
