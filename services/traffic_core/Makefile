.PHONY: build build-builder run-builder test-integration test-functional algorithms-comparison multithreading-comparison simulation-benchmark simulation-benchmark-suite

# Параметры хранения данных
DATA_VOLUME ?= traffic_data
# Раскомментируйте строку ниже, чтобы переключиться на локальную папку
# DATA_VOLUME := $(shell pwd)/data

# Базовый образ для сборки и тестов
BUILDER_IMAGE = traffic_core_builder

build-builder:
	@echo ">>> Building builder image (using docker cache)..."
	@DOCKER_BUILDKIT=1 docker build --target builder -t $(BUILDER_IMAGE) -f Dockerfile ../..

run-builder: build-builder
	docker run --rm --init --network host \
		-v $(DATA_VOLUME):/app/data \
		-e APP__DB__HOST=localhost \
		-e APP__DB__PORT=5432 \
		-e APP__DB__USER=postgres \
		-e APP__DB__PASSWORD=postgres \
		-e APP__DB__NAME=nav_mas \
		$(BUILDER_IMAGE) /app/services/traffic_core/build/src/graph_builder/traffic_graph_builder $(ARGS)

build-release:
	@echo ">>> Building release image..."
	DOCKER_BUILDKIT=1 docker build -t traffic_core -f Dockerfile ../..

run-router: build-release
	docker run --rm --init --network host \
		-v $(DATA_VOLUME):/app/data \
		traffic_core /app/data

# --- Тестирование ---

test-functional:
	@echo ">>> Running native C++ functional tests..."
	docker run --rm --init --network host \
		-v $(DATA_VOLUME):/app/data \
		$(BUILDER_IMAGE) /app/services/traffic_core/build/test_functional

test-integration:
	@echo ">>> Running Python Integration Tests (API & Protocol)..."
	pytest tests/test_integration.py -s $(ARGS)

# --- Бенчмарки ---

THREADS ?= 12
AFFINITY ?= 1
AVOID_OS ?= 1

throughput-bench:
	@mkdir -p $(HOME)/.ccache_docker
	docker run --rm --init --network host \
		-v $(DATA_VOLUME):/app/data \
		-v $(HOME)/.ccache_docker:/root/.cache/cache \
		$(BUILDER_IMAGE) /app/services/traffic_core/build/throughput_benchmark \
			--data /app/data \
			--threads $(THREADS) \
			--affinity $(AFFINITY) \
			--avoid-os $(AVOID_OS)

algorithms-comparison: build-builder
	@mkdir -p $(shell realpath ../..)/benchmarks/traffic-core/stats
	docker run --rm --init --network host \
		--user $(shell id -u):$(shell id -g) \
		-v $(DATA_VOLUME):/app/data \
		-v $(shell realpath ../..)/benchmarks:/app/benchmarks \
		$(BUILDER_IMAGE) taskset -c 0 /app/services/traffic_core/build/router_algorithms_comparison \
			--data /app/data \
			--out /app/benchmarks/traffic-core/stats/run_results.csv

multithreading-comparison: build-builder
	@mkdir -p $(shell realpath ../..)/benchmarks/traffic-core/stats
	docker run --rm --init --network host \
		--user $(shell id -u):$(shell id -g) \
		-v $(DATA_VOLUME):/app/data \
		-v $(shell realpath ../..)/benchmarks:/app/benchmarks \
		$(BUILDER_IMAGE) /app/services/traffic_core/build/router_multithreading_comparison \
			--data /app/data \
			--out /app/benchmarks/traffic-core/stats/multithreading_results.csv

simulation-benchmark: build-builder
	docker run --rm --init --network none \
		-v $(DATA_VOLUME):/app/data:ro \
		-v $(shell realpath ../..)/configs:/app/configs:ro \
		$(BUILDER_IMAGE) /app/services/traffic_core/build/simulation_benchmark $(ARGS)

# Нативная серия; CONFIG/PYTHON/ARGS можно переопределить снаружи.
SUITE_CONFIG ?= ../../benchmarks/traffic-core/configs/oracle_compare.toml
PYTHON ?= python3

simulation-benchmark-suite:
	$(PYTHON) ../../benchmarks/traffic-core/run_policy_suite.py \
		--config "$(SUITE_CONFIG)" $(ARGS)
