(function (window) {
	var throttleTimers = new WeakMap();
	var pendingChanges = new WeakMap();

	window.throttleElementChange = function (element, delay) {
		if (typeof window.elementChange !== "function") {
			return;
		}

		var wait = delay === undefined ? 100 : delay;

		if (throttleTimers.has(element)) {
			pendingChanges.set(element, true);
			return;
		}

		window.elementChange(element);
		throttleTimers.set(element, setTimeout(function () {
			throttleTimers.delete(element);
			if (pendingChanges.get(element)) {
				pendingChanges.delete(element);
				window.elementChange(element);
			}
		}, wait));
	};
})(window);
