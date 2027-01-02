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

### Backend (FastAPI + Python)
- **Data Normalization**: Robust CSV parsing with support for various NJIT formats
- **Constraint Solver**: Backtracking algorithm with intelligent pruning
- **AI Intent Pipeline**: Strict model output, deterministic catalog resolution, and a review gate
- **RESTful API**: Clean API endpoints for catalog, solving, and export
- **Type Safety**: Full pydantic models for validation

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
- Python 3.11+
- Node.js 18+
- pnpm 8+
- Poetry (Python package manager)
- A C++20 compiler for the scheduler package

#### Backend Setup

1. **Navigate to the API directory**
   ```bash
   cd api
   ```

2. **Install dependencies**
   ```bash
   poetry install --no-root
   ```

3. **Run the development server**
   ```bash
   poetry run uvicorn app.main:app --reload --port 8000
   ```

4. **Run tests**
   ```bash
   poetry run pytest
   ```

#### Build the C++20 solver directly

Poetry builds the solver package during installation, including on Render and in the API image. To work on the C++ library directly, run these commands from `api/`.

```bash
poetry run python -m pip install -r native/requirements-build.txt
poetry run cmake -S native -B build/native -DCMAKE_BUILD_TYPE=Release
poetry run cmake --build build/native --parallel 2
poetry run ctest --test-dir build/native --output-on-failure
poetry run cmake --install build/native --prefix .
poetry run pytest
```

`SOLVE_ENGINE=auto` uses the native module when it is installed. Set `SOLVE_ENGINE=python` to use the reference solver or `SOLVE_ENGINE=native` to require the module. The `/solve` response reports the engine that evaluated the request.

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

Python filters only the sections for requested courses and requirement groups, then passes compact section IDs and scoring inputs to C++ through pybind11. The native solver tries courses with the fewest available sections first, checks time overlaps with 64-bit occupancy masks, and uses the remaining courses' minimum and maximum credits to prune impossible branches. A bounded heap retains the highest-ranked distinct schedules.

The native solver can explore up to 100,000 section and elective choices per request. A completed native search returns the best schedules under the scoring rules. If it reaches the search limit, `/solve` returns the best results found so far with `search_complete: false`. The Python reference also limits how many valid schedules it will score. Its completion flag is false when it stops at either limit.

### Scoring & Ranking

Lower scores rank higher. The score accounts for gaps between classes, instructor preferences, open seats, delivery and time preferences, and a CRN tie-break.

### Solver benchmarks

Run `poetry run python -m scripts.benchmark_solver` from `api/` after building the native module. The script compares full-catalog Python, scoped Python, C++ with Python's candidate limit, and C++ with its standard search. It reports p50 and p95 solver and cache-miss API latency, search work, best scores, and peak process memory. The API measurements use an in-process HTTP client with rate limiting disabled and include response serialization.

These solver p95 results use 35 measured runs per workload on an arm64 Mac with Python 3.14 and the checked-in Spring 2027 catalog.

| Workload | Full-catalog Python | Scoped Python | C++ ranked search |
|---|---:|---:|---:|
| Four required courses | 5.11 ms | 1.43 ms | 0.48 ms |
| Two required courses plus two electives | 4.97 ms | 1.52 ms | 1.38 ms |
| Synthetic impossible credit limit | 7.07 ms | 6.96 ms | 0.07 ms |

The native search completed both catalog workloads and found lower scores than the capped Python search. For the synthetic workload, credit bounds rejected the request before visiting any of the 10,000 possible schedules.

## Project Structure

```
njitschedulepro/
├── api/                      # FastAPI backend
│   ├── app/
│   │   ├── ai_parser.py     # Strict AI intent extraction
│   │   ├── intent.py        # Requirement resolution and conflict checks
│   │   ├── main.py          # FastAPI app and endpoints
│   │   ├── models.py        # Pydantic data models
│   │   ├── normalizer.py    # CSV parsing and normalization
│   │   ├── solver.py        # Constraint solver
│   │   └── ics_export.py    # ICS calendar generation
│   ├── tests/               # Unit tests
│   ├── evals/               # Adversarial AI cases and latest results
│   ├── pyproject.toml       # Python dependencies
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
poetry run pytest
poetry run pytest --cov=app --cov-report=html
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
- `PYTHONUNBUFFERED=1` - Enable Python output buffering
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
