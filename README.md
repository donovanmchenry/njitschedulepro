# NJIT Schedule Pro

A production-ready course schedule generator for NJIT students that uses advanced constraint solving to find valid schedules based on course requirements, time availability, and preferences.

## Features

- **Smart Schedule Generation** with ranked results for course, availability, and credit constraints
- **Natural-Language Planning**: Turn a plain-English description into reviewed schedule constraints
- **Flexible Constraints**: Set unavailable time blocks, credit limits, and preferences
- **Strict Availability Enforcement**: Ensures no conflicts with unavailable time blocks
- **Rich Filtering**: Filter by course status, delivery mode, instructors, campus, honors classes, and more
- **Interactive Calendar**: Visual weekly calendar view with drag-free course display
- **Multiple Exports**: Download schedules as ICS calendar files or CSV
- **Bookmark Favorites**: Save and compare your favorite schedule options
- **Responsive Design**: Works seamlessly on desktop, tablet, and mobile

## Architecture

### Backend (C++20)

The standalone HTTP service handles catalog ingestion and lookup, schedule solving, Redis rate limits, Anthropic requests, professor ratings, prerequisites, sharing, and ICS and CSV exports. It keeps a read-only catalog snapshot for each in-flight request. FastAPI remains available as a compatibility reference for tests and benchmarks.

### Frontend (Next.js 14 + TypeScript)
- **Modern Stack**: React 18, TypeScript, Tailwind CSS
- **State Management**: Zustand for efficient global state
- **Responsive UI**: Mobile-first design with shadcn/ui components
- **Real-time Updates**: Instant feedback on schedule generation

## Quick Start

### Using Docker (Recommended)

1. **Clone the repository**
   ```bash
   cd njitschedulepro
   ```

2. **Ensure CSV files are in place**
   The application expects CSV files in the `courseschedules/` directory. The files should follow NJIT's course schedule format.

3. **Start the application**
   ```bash
   docker compose up
   ```

4. **Access the application**
   - Frontend: http://localhost:3000
   - API: http://localhost:8000
   - API Docs: http://localhost:8000/docs

### Local Development

#### Prerequisites

- A C++20 compiler, CMake 3.19 or later, libcurl, OpenSSL, zlib, ICU, and libxml2
- Node.js 20.9 or later and pnpm for the frontend
- Python 3.11 or later and Poetry for the reference implementation and comparison tests

#### Backend setup

On Debian, the native build dependencies are `build-essential cmake libcurl4-openssl-dev libssl-dev zlib1g-dev libicu-dev libxml2-dev`. On macOS with Homebrew, install `cmake openssl@3 icu4c` and use the system curl, zlib, and libxml2.

From `api/`, run the standalone backend.

```bash
pnpm run dev
```

If CMake does not find your Homebrew libraries, pass their roots during configure.

```bash
cmake -S native -B build/service -DCMAKE_BUILD_TYPE=Release \
  -DSCHEDULER_BUILD_SERVICE=ON -DSCHEDULER_BUILD_PYTHON=OFF \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" -DICU_ROOT="$(brew --prefix icu4c)"
cmake --build build/service --parallel 2
pnpm run start
```

Use `NJIT_REMOTE_CATALOG=0` to load catalog data from disk in an offline session. `NJIT_CATALOG_DIR` overrides the catalog path. To start the FastAPI reference locally, run `poetry install --no-root` followed by `poetry run uvicorn app.main:app --port 8000`.

#### Frontend Setup

1. **Navigate to the web directory**
   ```bash
   cd web
   ```

2. **Install dependencies**
   ```bash
   pnpm install
   ```

3. **Run the development server**
   ```bash
   pnpm dev
   ```

4. **Build for production**
   ```bash
   pnpm build
   pnpm start
   ```

#### Run Both (from root)
```bash
pnpm install
pnpm dev
```

## CSV Format

The application expects CSV files with the following columns:

| Column | Description | Example |
|--------|-------------|---------|
| Term | Semester code | `202610` |
| Course | Course code | `CS100` or `CS 100` |
| Title | Course title | `ROADMAP TO COMPUTING` |
| Section | Section number | `002` |
| CRN | Course Reference Number | `11757` |
| Days | Meeting days | `MW`, `TR`, `MWF` |
| Times | Meeting times | `11:30 AM - 12:50 PM` |
| Location | Room/building | `CKB 217` |
| Status | Section status | `Open`, `Closed`, `Waitlist` |
| Max | Max enrollment | `80` |
| Now | Current enrollment | `45` |
| Instructor | Instructor name | `Smith, John` |
| Delivery Mode | Delivery type | `Face-to-Face`, `Online`, `Hybrid` |
| Credits | Credit hours | `3` |
| Info | Additional info | URL or notes |
| Comments | Course comments | Special requirements |

### Day Codes
- `M` = Monday
- `T` = Tuesday
- `W` = Wednesday
- `R` = Thursday (R to avoid confusion with T)
- `F` = Friday
- `S` = Saturday
- `U` = Sunday

## Usage Guide

### 1. Select Courses
- Use the search box to find courses by code (e.g., "CS 100") or title
- Search requirements such as "CS/IS/IT/DS elective 300 or above"
- Click to add courses to your required list
- Remove courses by clicking the X button

You can also describe the schedule in plain language, check the interpreted courses,
requirements, unavailable times, and preferences, then apply it to the same controls.

### 2. Set Availability Constraints
- Select days and times when you are **unavailable**
- Add multiple blocks for work, commute, or other commitments
- Schedules will strictly avoid these time blocks

### 3. Configure Filters
- **Status**: Include Open, Waitlist, or Closed sections
- **Credits**: Set minimum and maximum credit limits
- **Max Gap**: Limit breaks between classes on the same day
- **Delivery Mode**: Filter by in-person, online, hybrid, or async
- **Honors Classes**: Toggle honors sections (H prefix) on/off

### 4. Generate Schedules
- Click "Generate Schedules" to run the solver
- View the highest-ranked schedules found by the search
- Schedules are sorted by minimal gaps and preferences

### 5. Review & Export
- Browse schedules in the calendar view
- Click schedules in the list to switch between options
- Bookmark favorites for comparison
- Download as ICS (import to Google Calendar) or CSV

## API Endpoints

### `GET /`
Health check and status

### `POST /ingest/csv`
Upload additional CSV files to the catalog
- **Body**: Multipart form with CSV file
- **Returns**: Ingestion status and catalog size

### `GET /catalog`
Retrieve course catalog with optional filtering
- **Query Params**: `course_key`, `search`, `limit`, `offset`
- **Returns**: List of offerings and metadata

### `GET /catalog/courses`
Get unique courses with section counts
- **Query Params**: `search`
- **Returns**: Aggregated course list

### `POST /solve`
Generate schedules based on constraints
- **Body**: `SolveRequest` JSON, including exact courses and optional course choice groups
- **Returns**: `SolveResponse` with schedules

### `POST /ai/parse-schedule`
Interpret a plain-language request into versioned, catalog-resolved constraints
- **Body**: `{ "prompt": "..." }`
- **Returns**: Reviewed intent, issues, confidence, rate-limit usage, and model telemetry
- **Design**: See [`docs/ai-scheduling.md`](docs/ai-scheduling.md)

### `POST /export/ics`
Export schedule as ICS calendar file
- **Body**: `Schedule` JSON + term dates
- **Returns**: Downloadable .ics file

### `POST /export/csv`
Export schedule as CSV
- **Body**: `Schedule` JSON
- **Returns**: Downloadable .csv file

## Algorithm Details

### Constraint Solver

Each catalog refresh builds a read-only C++ index of courses, CRNs, and section metadata, with weekly occupancy masks and time preferences precomputed. Each request uses the native snapshot directly. C++ filters sections for the requested courses and requirement groups, tries the courses with the fewest available sections first, and uses the remaining courses' minimum and maximum credits to prune impossible branches. A bounded heap retains the highest-ranked distinct schedules. The HTTP service serializes returned section IDs using the catalog snapshot held by the request.

The native solver can explore up to 100,000 section and elective choices per request. A completed native search returns the best schedules under the scoring rules. If it reaches the search limit, `/solve` returns the best results found so far with `search_complete: false`. The Python reference also limits how many valid schedules it will score. Its completion flag is false when it stops at either limit.

### Scoring & Ranking

Lower scores rank higher. The score accounts for gaps between classes, instructor preferences, open seats, delivery and time preferences, and a CRN tie-break.

### Solver benchmarks

Run `poetry run python -m scripts.benchmark_solver` from `api/` after installing the native module. The script compares full-catalog Python, scoped Python, indexed C++ with Python's candidate limit, and indexed C++ with its standard search. It reports p50 and p95 solver and cache-miss API latency, catalog rebuild time, search work, best scores, and peak process memory. The API measurements use an in-process HTTP client with rate limiting disabled and include response serialization.

These local results compare the previous C++ solver, which prepared inputs in Python for every request, with the indexed solver. Each mode ran 35 timed requests per workload on an arm64 Mac with Python 3.14 and the checked-in Spring 2027 catalog.

| Workload | Solver p50, previous → indexed | Cache-miss API p50, previous → indexed |
|---|---:|---:|
| Four required courses | 0.353 → 0.261 ms | 1.955 → 1.911 ms |
| Two required courses plus two electives | 1.004 → 0.874 ms | 2.645 → 2.533 ms |
| Synthetic impossible credit limit | 0.052 → 0.007 ms | 0.692 → 0.657 ms |

The previous and indexed solvers returned the same ranked schedules and visited the same number of search nodes in each workload. For the synthetic workload, both rejected the request before visiting any of the 10,000 possible schedules.

### HTTP benchmark

Run `poetry run python -m scripts.benchmark_native_api` from `api/` after building the standalone service and installing the Python reference dependencies. It starts both implementations on loopback, repeats the same three workloads with cache misses, and checks the complete ranked responses for equality.

In a 35-run local comparison on the Spring 2027 catalog, the C++ HTTP service returned the same schedules as FastAPI. Times include the HTTP round trip over loopback.

| Workload | Median, FastAPI → C++ | p95, FastAPI → C++ |
|---|---:|---:|
| Four required courses | 1.943 → 0.886 ms | 2.308 → 1.871 ms |
| Two required courses plus two electives | 2.696 → 1.532 ms | 4.612 → 1.885 ms |
| Synthetic impossible credit limit | 0.778 → 0.337 ms | 0.905 → 0.430 ms |

Median CSV normalization time for the 5,744-section catalog fell from 204 ms to 37 ms. The C++ importer matched the Python reference field for field on the checked-in Spring and Fall catalogs and the newer Spring export.

### Catalog refresh

The `njit_catalog_scraper` executable downloads and validates every NJIT Banner results page before writing registration CSVs. Use `--assets-dir` to publish the builder's static catalog and compressed API snapshot in the same run. Pass `--from-csv` to rebuild assets from existing CSVs without a network request. The scheduled workflow uses the C++ executable for both semesters.

## Project Structure

```
njitschedulepro/
├── api/                      # Backend and catalog tools
│   ├── native/               # C++ solver, indexes, and ingestion
│   │   └── service/         # HTTP API, integrations, and registration scraper
│   ├── app/                  # FastAPI compatibility reference
│   ├── data/                 # API schema and academic requirements
│   ├── tests/                # Reference and native HTTP tests
│   └── Dockerfile
├── web/                      # Next.js frontend
│   ├── src/
│   │   ├── app/             # Next.js app router
│   │   ├── components/      # React components
│   │   ├── lib/             # Utilities and state
│   │   └── types/           # TypeScript types
│   ├── package.json
│   └── Dockerfile
├── courseschedules/         # CSV data directory
├── docker-compose.yml       # Docker orchestration
├── package.json             # Monorepo root
└── README.md
```

## Testing

### Backend Tests
```bash
cd api
ctest --test-dir build/service --output-on-failure
poetry run pytest
```

### Frontend Tests
```bash
cd web
pnpm test
pnpm test:coverage
```

## Deployment

### Production Build
```bash
# Build both services
docker compose build

# Run in production mode
docker compose up -d
```

### Environment Variables

#### API
- `PORT` sets the listening port. It defaults to `8000`.
- `NJIT_CATALOG_DIR` and `NJIT_DATA_DIR` override the catalog and runtime data paths.
- `TRUST_PROXY=1` enables the client address appended by a trusted reverse proxy. Render enables this by default. Leave it unset outside Render when clients can connect directly.
- `ANTHROPIC_API_KEY` - Server-side key used by the AI schedule assistant
- `ANTHROPIC_MODEL` - Optional model override (defaults to `claude-haiku-4-5-20251001`)
- `REDIS_URL` - Redis/Valkey connection used for atomic shared rate limits in production
- `AI_*_LIMIT_*` - Optional quota overrides; see `.env.example` for defaults

#### Web
- `NEXT_PUBLIC_API_BASE_URL` - Optional public API URL used by the browser
- `API_PROXY_TARGET` - Server-side API target for the `/api` proxy (defaults to `http://localhost:8000`)

## Troubleshooting

### No schedules found
- **Cause**: Constraints are too restrictive
- **Solution**:
  - Remove some availability constraints
  - Include Waitlist/Closed sections
  - Reduce credit requirements
  - Adjust time window filters

### Slow schedule generation
- **Cause**: Large number of sections or complex constraints
- **Solution**:
  - Filter by status (Open only)
  - Reduce max_results parameter
  - Add time window filters (earliest_start, latest_end)

### CSV import errors
- **Cause**: Incorrect format or missing columns
- **Solution**:
  - Verify CSV has all required columns
  - Check date/time formats (e.g., "11:30 AM - 12:50 PM")
  - Ensure day codes are correct (M, T, W, R, F)

## Contributing

### Code Style
- **Python**: Black formatter, Ruff linter
- **TypeScript**: ESLint with Next.js config
- **Commits**: Conventional commits format

### Development Workflow
1. Create feature branch
2. Make changes with tests
3. Run linters and tests
4. Submit pull request

## License

This project is provided as-is for educational purposes.

## Acknowledgments

- NJIT for course schedule data
- FastAPI and Next.js communities
- Contributors and testers

## Support

For issues, questions, or contributions, please open an issue on the repository.

---

Built by Donovan McHenry
