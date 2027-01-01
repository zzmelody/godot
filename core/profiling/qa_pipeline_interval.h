// QA trace only. Relate waits to worker IDs without sampling addresses.
#pragma once

#if defined(ANDROID_ENABLED)
#include <android/trace.h>
#include <cstdio>
#include <atomic>
#include <cstdint>

inline std::atomic<int64_t> qa_pipeline_input_bytes{ -1 };

class QAPipelineInterval {
	bool enabled = false;
public:
	QAPipelineInterval() = default;
	QAPipelineInterval(const QAPipelineInterval &) = delete;
	void begin(const char *p_label) {
		ATrace_beginSection(p_label);
		enabled = true;
	}
	~QAPipelineInterval() {
		if (enabled) {
			ATrace_endSection();
		}
	}
};

#define QA_PIPELINE_SCOPE(handle, ...) \
	QAPipelineInterval handle; \
	if (ATrace_isEnabled()) { \
		char qa_buf[120]; \
		std::snprintf(qa_buf, sizeof(qa_buf), "RR/" __VA_ARGS__); \
		handle.begin(qa_buf); \
	}
#else
#define QA_PIPELINE_SCOPE(handle, ...)
#endif
