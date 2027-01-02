FROM python:3.11-slim AS base

RUN apt-get update && apt-get install --no-install-recommends -y libstdc++6 \
    && rm -rf /var/lib/apt/lists/*

FROM base AS dependencies

WORKDIR /app
RUN apt-get update && apt-get install --no-install-recommends -y g++ \
    && rm -rf /var/lib/apt/lists/*
RUN python -m venv /opt/njit-venv && python -m pip install --no-cache-dir poetry
ENV VIRTUAL_ENV=/opt/njit-venv
ENV PATH="/opt/njit-venv/bin:${PATH}"
COPY pyproject.toml poetry.lock ./
COPY native ./native
RUN poetry install --only main --no-interaction --no-ansi --no-root

FROM base

WORKDIR /app
ENV PATH="/opt/njit-venv/bin:${PATH}"
COPY --from=dependencies /opt/njit-venv/ /opt/njit-venv/
COPY app ./app
COPY data ./data

# Mount the catalog at /app/courseschedules when using Docker Compose.
EXPOSE 8000
CMD ["uvicorn", "app.main:app", "--host", "0.0.0.0", "--port", "8000"]
