// ============================================================================
//  School Management System
//  ---------------------------------------------------------------------------

#include <iostream>
#include <string>
#include <vector>
#include <sstream>
#include <iomanip>
#include <limits>
#include <functional>
#include <cstdint>

#include "sqlite3.h"

// ============================================================================
//  1. Database handle + low-level helpers
// ============================================================================

// Global database handle. A single connection is enough for a console app and
// makes call sites short. It is opened in main() and closed on shutdown.
static sqlite3* g_db = nullptr;

// Run a SQL statement that does not return rows (CREATE, INSERT, UPDATE,
// DELETE). Prints the SQLite error message on failure. Returns true on
// success so callers can branch on the result.
static bool exec_sql(const std::string& sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(g_db, sql.c_str(), nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::cerr << "SQL error: " << (err ? err : "?") << "\n";
        sqlite3_free(err);
        return false;
    }
    return true;
}

// Prepare a statement and bind a sequence of parameters of mixed types.
// Using a small variant-ish union avoids dragging in <variant>.
struct Bind {
    enum class K { Int, Double, Text, Null } kind;
    long long      i = 0;
    double         d = 0.0;
    std::string    s;

    static Bind Int_(long long v)              { Bind b; b.kind = K::Int;    b.i = v; return b; }
    static Bind Double_(double v)              { Bind b; b.kind = K::Double; b.d = v; return b; }
    static Bind Text_(std::string v)           { Bind b; b.kind = K::Text;   b.s = std::move(v); return b; }
    static Bind Null_()                        { Bind b; b.kind = K::Null;   return b; }
};

// Execute a parameterised non-query statement. Safer than concatenating
// user input into SQL (avoids quote-escaping bugs and SQL injection).
static bool exec_prepared(const std::string& sql, const std::vector<Bind>& params) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(g_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Prepare error: " << sqlite3_errmsg(g_db) << "\n";
        return false;
    }
    for (size_t i = 0; i < params.size(); ++i) {
        const auto& p = params[i];
        int idx = static_cast<int>(i + 1);
        switch (p.kind) {
            case Bind::K::Int:    sqlite3_bind_int64(stmt, idx, p.i); break;
            case Bind::K::Double: sqlite3_bind_double(stmt, idx, p.d); break;
            case Bind::K::Text:   sqlite3_bind_text(stmt, idx, p.s.c_str(), -1, SQLITE_TRANSIENT); break;
            case Bind::K::Null:   sqlite3_bind_null(stmt, idx); break;
        }
    }
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    if (!ok) std::cerr << "Step error: " << sqlite3_errmsg(g_db) << "\n";
    sqlite3_finalize(stmt);
    return ok;
}

// Run a SELECT statement and invoke `on_row` once per row. The callback
// receives the prepared statement so it can pull columns via sqlite3_column_*.
static void query(const std::string& sql,
                  const std::vector<Bind>& params,
                  const std::function<void(sqlite3_stmt*)>& on_row) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(g_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Prepare error: " << sqlite3_errmsg(g_db) << "\n";
        return;
    }
    for (size_t i = 0; i < params.size(); ++i) {
        const auto& p = params[i];
        int idx = static_cast<int>(i + 1);
        switch (p.kind) {
            case Bind::K::Int:    sqlite3_bind_int64(stmt, idx, p.i); break;
            case Bind::K::Double: sqlite3_bind_double(stmt, idx, p.d); break;
            case Bind::K::Text:   sqlite3_bind_text(stmt, idx, p.s.c_str(), -1, SQLITE_TRANSIENT); break;
            case Bind::K::Null:   sqlite3_bind_null(stmt, idx); break;
        }
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) on_row(stmt);
    sqlite3_finalize(stmt);
}

// Convenience: read a TEXT column as std::string, treating NULL as "".
static std::string col_text(sqlite3_stmt* s, int i) {
    const unsigned char* p = sqlite3_column_text(s, i);
    return p ? reinterpret_cast<const char*>(p) : "";
}

// ============================================================================
//  2. Interactive input helpers
// ============================================================================

// Read a whole line from stdin. Handles the case where the input buffer
// still contains a leftover newline from a previous `cin >> ...`.
static std::string read_line() {
    std::string line;
    if (!std::getline(std::cin, line)) {
        // Reset EOF/fail state so the program can continue.
        std::cin.clear();
        return "";
    }
    return line;
}

// Prompt the user for a free-form string. Empty input is allowed (returned
// as ""), which lets the caller treat it as "skip / keep current value".
static std::string prompt_str(const std::string& label) {
    std::cout << "  " << label << ": ";
    return read_line();
}

// Prompt for an integer. Re-asks until the user types a valid number.
static long long prompt_int(const std::string& label) {
    while (true) {
        std::cout << "  " << label << ": ";
        std::string s = read_line();
        try {
            return std::stoll(s);
        } catch (...) {
            std::cout << "  ! Please enter a valid integer.\n";
        }
    }
}

// Prompt for a floating-point number (used for pay, grades, etc.).
static double prompt_double(const std::string& label) {
    while (true) {
        std::cout << "  " << label << ": ";
        std::string s = read_line();
        try {
            return std::stod(s);
        } catch (...) {
            std::cout << "  ! Please enter a valid number.\n";
        }
    }
}

// Yes/No prompt; treats Y / y / yes (any case) as true.
static bool prompt_yes(const std::string& label) {
    std::cout << "  " << label << " [y/N]: ";
    std::string s = read_line();
    return !s.empty() && (s[0] == 'y' || s[0] == 'Y');
}

// Pause until the user hits Enter — used after listings so the menu doesn't
// scroll away immediately.
static void pause_enter() {
    std::cout << "\n  (press Enter to continue)";
    read_line();
}

// ============================================================================
//  3. Schema initialisation
// ============================================================================

// Create all tables on first run. `IF NOT EXISTS` makes this idempotent, so
// it is safe to call every time the program starts.
//
// Design notes:
//   * Flexible / variable fields (timetable, abilities, featured classes)
//     are stored as plain TEXT — the user can put a free-form description
//     or a comma-separated list. Over-normalising would add a lot of
//     code for little gain in a console app.
//   * Foreign keys use ON DELETE CASCADE so removing a parent (e.g. a
//     student) also wipes their grades and attendance.
static void init_db() {
    exec_sql("PRAGMA foreign_keys = ON;");

    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS buildings (
            id    INTEGER PRIMARY KEY AUTOINCREMENT,
            name  TEXT NOT NULL,
            areas TEXT          -- e.g. "classrooms, science lab, gym"
        );
    )SQL");

    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS rooms (
            id               INTEGER PRIMARY KEY AUTOINCREMENT,
            building_id      INTEGER NOT NULL,
            name             TEXT NOT NULL,
            capacity         INTEGER NOT NULL DEFAULT 0,
            featured_classes TEXT,   -- which courses/classes this room hosts
            timetable        TEXT,   -- free-form weekly schedule
            FOREIGN KEY (building_id) REFERENCES buildings(id) ON DELETE CASCADE
        );
    )SQL");

    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS students (
            id          INTEGER PRIMARY KEY AUTOINCREMENT,
            name        TEXT NOT NULL,
            dob         TEXT,        -- ISO date, free-form
            address     TEXT,
            phone       TEXT,
            email       TEXT,
            grade_level TEXT         -- e.g. "Grade 9", "Year 11"
        );
    )SQL");

    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS teachers (
            id        INTEGER PRIMARY KEY AUTOINCREMENT,
            name      TEXT NOT NULL,
            dob       TEXT,
            address   TEXT,
            phone     TEXT,
            email     TEXT,
            pay       REAL NOT NULL DEFAULT 0,
            abilities TEXT,          -- subjects / skills
            timetable TEXT
        );
    )SQL");

    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS employees (
            id        INTEGER PRIMARY KEY AUTOINCREMENT,
            name      TEXT NOT NULL,
            dob       TEXT,
            address   TEXT,
            phone     TEXT,
            email     TEXT,
            role      TEXT,          -- e.g. janitor, secretary, cook
            pay       REAL NOT NULL DEFAULT 0,
            timetable TEXT
        );
    )SQL");

    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS courses (
            id        INTEGER PRIMARY KEY AUTOINCREMENT,
            name      TEXT NOT NULL,
            info      TEXT,          -- description / syllabus
            exam_info TEXT           -- when/how the course is examined
        );
    )SQL");

    // Many-to-many: which teachers teach which courses.
    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS teacher_courses (
            teacher_id INTEGER NOT NULL,
            course_id  INTEGER NOT NULL,
            PRIMARY KEY (teacher_id, course_id),
            FOREIGN KEY (teacher_id) REFERENCES teachers(id) ON DELETE CASCADE,
            FOREIGN KEY (course_id)  REFERENCES courses(id)  ON DELETE CASCADE
        );
    )SQL");

    // Student grades, one row per exam/assessment.
    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS grades (
            id         INTEGER PRIMARY KEY AUTOINCREMENT,
            student_id INTEGER NOT NULL,
            course_id  INTEGER NOT NULL,
            exam_name  TEXT,
            score      REAL NOT NULL,
            FOREIGN KEY (student_id) REFERENCES students(id) ON DELETE CASCADE,
            FOREIGN KEY (course_id)  REFERENCES courses(id)  ON DELETE CASCADE
        );
    )SQL");

    // Per-day attendance entries.
    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS attendance (
            id         INTEGER PRIMARY KEY AUTOINCREMENT,
            student_id INTEGER NOT NULL,
            day        TEXT NOT NULL,           -- ISO date string
            status     TEXT NOT NULL,           -- present / absent / late
            FOREIGN KEY (student_id) REFERENCES students(id) ON DELETE CASCADE
        );
    )SQL");
}

// ============================================================================
//  Small helpers shared by entity menus
// ============================================================================

// Print a horizontal banner. Used at the top of every menu so the user can
// see what context they are in.
static void banner(const std::string& title) {
    std::cout << "\n=== " << title << " ===\n";
}

// Generic "pick an ID" helper. Returns 0 if the user cancels with empty input.
static long long prompt_id(const std::string& label) {
    std::cout << "  " << label << " (0 to cancel): ";
    std::string s = read_line();
    if (s.empty()) return 0;
    try { return std::stoll(s); } catch (...) { return 0; }
}

// ============================================================================
//  4a. Buildings
// ============================================================================

static void building_add() {
    banner("New building");
    std::string name  = prompt_str("Name");
    std::string areas = prompt_str("Areas (e.g. classrooms, science lab, gym)");
    exec_prepared(
        "INSERT INTO buildings(name, areas) VALUES(?, ?);",
        { Bind::Text_(name), Bind::Text_(areas) });
    std::cout << "  + Building saved.\n";
}

static void building_list() {
    banner("Buildings");
    std::cout << std::left << std::setw(5) << "ID" << std::setw(25) << "Name" << "Areas\n";
    std::cout << std::string(60, '-') << "\n";
    query("SELECT id, name, areas FROM buildings ORDER BY id;", {},
        [](sqlite3_stmt* s) {
            std::cout << std::left
                      << std::setw(5)  << sqlite3_column_int64(s, 0)
                      << std::setw(25) << col_text(s, 1)
                      << col_text(s, 2) << "\n";
        });
}

static void building_update() {
    long long id = prompt_id("Building ID to edit");
    if (!id) return;
    std::cout << "  (leave blank to keep current value)\n";
    std::string name  = prompt_str("New name");
    std::string areas = prompt_str("New areas");
    if (!name.empty())
        exec_prepared("UPDATE buildings SET name=? WHERE id=?;",
                      { Bind::Text_(name), Bind::Int_(id) });
    if (!areas.empty())
        exec_prepared("UPDATE buildings SET areas=? WHERE id=?;",
                      { Bind::Text_(areas), Bind::Int_(id) });
    std::cout << "  ~ Updated.\n";
}

static void building_delete() {
    long long id = prompt_id("Building ID to delete");
    if (!id) return;
    if (!prompt_yes("Are you sure? This also removes its rooms")) return;
    exec_prepared("DELETE FROM buildings WHERE id=?;", { Bind::Int_(id) });
    std::cout << "  - Deleted.\n";
}

static void building_menu() {
    while (true) {
        banner("Buildings menu");
        std::cout << "  1) Add building\n"
                     "  2) List buildings\n"
                     "  3) Edit building\n"
                     "  4) Delete building\n"
                     "  0) Back\n";
        long long c = prompt_int("Choice");
        switch (c) {
            case 1: building_add();    break;
            case 2: building_list();   pause_enter(); break;
            case 3: building_update(); break;
            case 4: building_delete(); break;
            case 0: return;
            default: std::cout << "  ! Unknown option.\n";
        }
    }
}

// ============================================================================
//  4b. Rooms
// ============================================================================

static void room_add() {
    banner("New room");
    long long bid = prompt_int("Building ID");
    std::string name             = prompt_str("Name (e.g. 'Lab A1')");
    long long   capacity         = prompt_int("Capacity");
    std::string featured         = prompt_str("Featured classes / courses");
    std::string timetable        = prompt_str("Timetable (free-form)");
    exec_prepared(
        "INSERT INTO rooms(building_id, name, capacity, featured_classes, timetable) "
        "VALUES(?, ?, ?, ?, ?);",
        { Bind::Int_(bid), Bind::Text_(name), Bind::Int_(capacity),
          Bind::Text_(featured), Bind::Text_(timetable) });
    std::cout << "  + Room saved.\n";
}

static void room_list() {
    banner("Rooms");
    std::cout << std::left
              << std::setw(5)  << "ID"
              << std::setw(20) << "Building"
              << std::setw(20) << "Name"
              << std::setw(6)  << "Cap"
              << "Featured\n";
    std::cout << std::string(80, '-') << "\n";
    query(
        "SELECT r.id, b.name, r.name, r.capacity, r.featured_classes "
        "FROM rooms r LEFT JOIN buildings b ON b.id = r.building_id "
        "ORDER BY r.id;",
        {},
        [](sqlite3_stmt* s) {
            std::cout << std::left
                      << std::setw(5)  << sqlite3_column_int64(s, 0)
                      << std::setw(20) << col_text(s, 1)
                      << std::setw(20) << col_text(s, 2)
                      << std::setw(6)  << sqlite3_column_int64(s, 3)
                      << col_text(s, 4) << "\n";
        });
}

static void room_view() {
    long long id = prompt_id("Room ID to view");
    if (!id) return;
    query(
        "SELECT r.id, b.name, r.name, r.capacity, r.featured_classes, r.timetable "
        "FROM rooms r LEFT JOIN buildings b ON b.id = r.building_id "
        "WHERE r.id = ?;",
        { Bind::Int_(id) },
        [](sqlite3_stmt* s) {
            std::cout << "\n  ID:        " << sqlite3_column_int64(s, 0) << "\n"
                      << "  Building:  " << col_text(s, 1)               << "\n"
                      << "  Name:      " << col_text(s, 2)               << "\n"
                      << "  Capacity:  " << sqlite3_column_int64(s, 3)   << "\n"
                      << "  Featured:  " << col_text(s, 4)               << "\n"
                      << "  Timetable: " << col_text(s, 5)               << "\n";
        });
}

static void room_delete() {
    long long id = prompt_id("Room ID to delete");
    if (!id) return;
    exec_prepared("DELETE FROM rooms WHERE id=?;", { Bind::Int_(id) });
    std::cout << "  - Deleted.\n";
}

static void room_menu() {
    while (true) {
        banner("Rooms menu");
        std::cout << "  1) Add room\n"
                     "  2) List rooms\n"
                     "  3) View room details\n"
                     "  4) Delete room\n"
                     "  0) Back\n";
        long long c = prompt_int("Choice");
        switch (c) {
            case 1: room_add();    break;
            case 2: room_list();   pause_enter(); break;
            case 3: room_view();   pause_enter(); break;
            case 4: room_delete(); break;
            case 0: return;
            default: std::cout << "  ! Unknown option.\n";
        }
    }
}

// ============================================================================
//  4c. Students (+ grades & attendance)
// ============================================================================

static void student_add() {
    banner("New student");
    std::string name    = prompt_str("Full name");
    std::string dob     = prompt_str("Date of birth (YYYY-MM-DD)");
    std::string addr    = prompt_str("Address");
    std::string phone   = prompt_str("Phone");
    std::string email   = prompt_str("Email");
    std::string grade   = prompt_str("Grade level");
    exec_prepared(
        "INSERT INTO students(name, dob, address, phone, email, grade_level) "
        "VALUES(?, ?, ?, ?, ?, ?);",
        { Bind::Text_(name), Bind::Text_(dob), Bind::Text_(addr),
          Bind::Text_(phone), Bind::Text_(email), Bind::Text_(grade) });
    std::cout << "  + Student saved.\n";
}

static void student_list() {
    banner("Students");
    std::cout << std::left
              << std::setw(5)  << "ID"
              << std::setw(25) << "Name"
              << std::setw(15) << "Grade"
              << "Email\n";
    std::cout << std::string(70, '-') << "\n";
    query("SELECT id, name, grade_level, email FROM students ORDER BY id;", {},
        [](sqlite3_stmt* s) {
            std::cout << std::left
                      << std::setw(5)  << sqlite3_column_int64(s, 0)
                      << std::setw(25) << col_text(s, 1)
                      << std::setw(15) << col_text(s, 2)
                      << col_text(s, 3) << "\n";
        });
}

static void student_view() {
    long long id = prompt_id("Student ID");
    if (!id) return;
    query(
        "SELECT name, dob, address, phone, email, grade_level FROM students WHERE id=?;",
        { Bind::Int_(id) },
        [id](sqlite3_stmt* s) {
            std::cout << "\n  Name:    " << col_text(s, 0) << " (ID " << id << ")\n"
                      << "  DOB:     " << col_text(s, 1) << "\n"
                      << "  Address: " << col_text(s, 2) << "\n"
                      << "  Phone:   " << col_text(s, 3) << "\n"
                      << "  Email:   " << col_text(s, 4) << "\n"
                      << "  Grade:   " << col_text(s, 5) << "\n";
        });
    std::cout << "\n  -- Grades --\n";
    query(
        "SELECT c.name, g.exam_name, g.score "
        "FROM grades g JOIN courses c ON c.id = g.course_id "
        "WHERE g.student_id = ? ORDER BY c.name;",
        { Bind::Int_(id) },
        [](sqlite3_stmt* s) {
            std::cout << "    " << col_text(s, 0)
                      << " / "   << col_text(s, 1)
                      << " : "   << sqlite3_column_double(s, 2) << "\n";
        });
    std::cout << "\n  -- Attendance --\n";
    query(
        "SELECT day, status FROM attendance WHERE student_id=? ORDER BY day DESC LIMIT 20;",
        { Bind::Int_(id) },
        [](sqlite3_stmt* s) {
            std::cout << "    " << col_text(s, 0) << "  " << col_text(s, 1) << "\n";
        });
}

static void student_delete() {
    long long id = prompt_id("Student ID to delete");
    if (!id) return;
    if (!prompt_yes("Delete the student plus their grades and attendance")) return;
    exec_prepared("DELETE FROM students WHERE id=?;", { Bind::Int_(id) });
    std::cout << "  - Deleted.\n";
}

static void student_add_grade() {
    long long sid = prompt_id("Student ID");
    if (!sid) return;
    long long cid = prompt_id("Course ID");
    if (!cid) return;
    std::string exam = prompt_str("Exam name");
    double      score = prompt_double("Score");
    exec_prepared(
        "INSERT INTO grades(student_id, course_id, exam_name, score) VALUES(?, ?, ?, ?);",
        { Bind::Int_(sid), Bind::Int_(cid), Bind::Text_(exam), Bind::Double_(score) });
    std::cout << "  + Grade recorded.\n";
}

static void student_add_attendance() {
    long long sid = prompt_id("Student ID");
    if (!sid) return;
    std::string day    = prompt_str("Date (YYYY-MM-DD)");
    std::string status = prompt_str("Status (present/absent/late)");
    exec_prepared(
        "INSERT INTO attendance(student_id, day, status) VALUES(?, ?, ?);",
        { Bind::Int_(sid), Bind::Text_(day), Bind::Text_(status) });
    std::cout << "  + Attendance recorded.\n";
}

static void student_menu() {
    while (true) {
        banner("Students menu");
        std::cout << "  1) Add student\n"
                     "  2) List students\n"
                     "  3) View student profile\n"
                     "  4) Record a grade\n"
                     "  5) Record attendance\n"
                     "  6) Delete student\n"
                     "  0) Back\n";
        long long c = prompt_int("Choice");
        switch (c) {
            case 1: student_add();            break;
            case 2: student_list();           pause_enter(); break;
            case 3: student_view();           pause_enter(); break;
            case 4: student_add_grade();      break;
            case 5: student_add_attendance(); break;
            case 6: student_delete();         break;
            case 0: return;
            default: std::cout << "  ! Unknown option.\n";
        }
    }
}

// ============================================================================
//  4d. Teachers (+ course assignments)
// ============================================================================

static void teacher_add() {
    banner("New teacher");
    std::string name      = prompt_str("Full name");
    std::string dob       = prompt_str("Date of birth (YYYY-MM-DD)");
    std::string addr      = prompt_str("Address");
    std::string phone     = prompt_str("Phone");
    std::string email     = prompt_str("Email");
    double      pay       = prompt_double("Pay (per period)");
    std::string abilities = prompt_str("Abilities / subjects");
    std::string timetable = prompt_str("Timetable (free-form)");
    exec_prepared(
        "INSERT INTO teachers(name, dob, address, phone, email, pay, abilities, timetable) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?);",
        { Bind::Text_(name), Bind::Text_(dob), Bind::Text_(addr),
          Bind::Text_(phone), Bind::Text_(email), Bind::Double_(pay),
          Bind::Text_(abilities), Bind::Text_(timetable) });
    std::cout << "  + Teacher saved.\n";
}

static void teacher_list() {
    banner("Teachers");
    std::cout << std::left
              << std::setw(5)  << "ID"
              << std::setw(25) << "Name"
              << std::setw(10) << "Pay"
              << "Abilities\n";
    std::cout << std::string(70, '-') << "\n";
    query("SELECT id, name, pay, abilities FROM teachers ORDER BY id;", {},
        [](sqlite3_stmt* s) {
            std::cout << std::left
                      << std::setw(5)  << sqlite3_column_int64(s, 0)
                      << std::setw(25) << col_text(s, 1)
                      << std::setw(10) << std::fixed << std::setprecision(2)
                                       << sqlite3_column_double(s, 2)
                      << col_text(s, 3) << "\n";
        });
}

static void teacher_view() {
    long long id = prompt_id("Teacher ID");
    if (!id) return;
    query(
        "SELECT name, dob, address, phone, email, pay, abilities, timetable "
        "FROM teachers WHERE id=?;",
        { Bind::Int_(id) },
        [id](sqlite3_stmt* s) {
            std::cout << "\n  Name:      " << col_text(s, 0) << " (ID " << id << ")\n"
                      << "  DOB:       " << col_text(s, 1) << "\n"
                      << "  Address:   " << col_text(s, 2) << "\n"
                      << "  Phone:     " << col_text(s, 3) << "\n"
                      << "  Email:     " << col_text(s, 4) << "\n"
                      << "  Pay:       " << sqlite3_column_double(s, 5) << "\n"
                      << "  Abilities: " << col_text(s, 6) << "\n"
                      << "  Timetable: " << col_text(s, 7) << "\n";
        });
    std::cout << "\n  -- Assigned courses --\n";
    query(
        "SELECT c.id, c.name FROM teacher_courses tc "
        "JOIN courses c ON c.id = tc.course_id WHERE tc.teacher_id=?;",
        { Bind::Int_(id) },
        [](sqlite3_stmt* s) {
            std::cout << "    [" << sqlite3_column_int64(s, 0) << "] " << col_text(s, 1) << "\n";
        });
}

static void teacher_assign_course() {
    long long tid = prompt_id("Teacher ID");
    if (!tid) return;
    long long cid = prompt_id("Course ID to assign");
    if (!cid) return;
    exec_prepared(
        "INSERT OR IGNORE INTO teacher_courses(teacher_id, course_id) VALUES(?, ?);",
        { Bind::Int_(tid), Bind::Int_(cid) });
    std::cout << "  + Assignment saved.\n";
}

static void teacher_delete() {
    long long id = prompt_id("Teacher ID to delete");
    if (!id) return;
    if (!prompt_yes("Confirm deletion")) return;
    exec_prepared("DELETE FROM teachers WHERE id=?;", { Bind::Int_(id) });
    std::cout << "  - Deleted.\n";
}

static void teacher_menu() {
    while (true) {
        banner("Teachers menu");
        std::cout << "  1) Add teacher\n"
                     "  2) List teachers\n"
                     "  3) View teacher profile\n"
                     "  4) Assign course to teacher\n"
                     "  5) Delete teacher\n"
                     "  0) Back\n";
        long long c = prompt_int("Choice");
        switch (c) {
            case 1: teacher_add();           break;
            case 2: teacher_list();          pause_enter(); break;
            case 3: teacher_view();          pause_enter(); break;
            case 4: teacher_assign_course(); break;
            case 5: teacher_delete();        break;
            case 0: return;
            default: std::cout << "  ! Unknown option.\n";
        }
    }
}

// ============================================================================
//  4e. Employees (non-teaching staff)
// ============================================================================

static void employee_add() {
    banner("New employee");
    std::string name      = prompt_str("Full name");
    std::string dob       = prompt_str("Date of birth (YYYY-MM-DD)");
    std::string addr      = prompt_str("Address");
    std::string phone     = prompt_str("Phone");
    std::string email     = prompt_str("Email");
    std::string role      = prompt_str("Role (janitor, secretary, ...)");
    double      pay       = prompt_double("Pay");
    std::string timetable = prompt_str("Timetable (free-form)");
    exec_prepared(
        "INSERT INTO employees(name, dob, address, phone, email, role, pay, timetable) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?);",
        { Bind::Text_(name), Bind::Text_(dob), Bind::Text_(addr),
          Bind::Text_(phone), Bind::Text_(email), Bind::Text_(role),
          Bind::Double_(pay), Bind::Text_(timetable) });
    std::cout << "  + Employee saved.\n";
}

static void employee_list() {
    banner("Employees");
    std::cout << std::left
              << std::setw(5)  << "ID"
              << std::setw(25) << "Name"
              << std::setw(20) << "Role"
              << "Pay\n";
    std::cout << std::string(70, '-') << "\n";
    query("SELECT id, name, role, pay FROM employees ORDER BY id;", {},
        [](sqlite3_stmt* s) {
            std::cout << std::left
                      << std::setw(5)  << sqlite3_column_int64(s, 0)
                      << std::setw(25) << col_text(s, 1)
                      << std::setw(20) << col_text(s, 2)
                      << std::fixed << std::setprecision(2)
                      << sqlite3_column_double(s, 3) << "\n";
        });
}

static void employee_delete() {
    long long id = prompt_id("Employee ID to delete");
    if (!id) return;
    if (!prompt_yes("Confirm deletion")) return;
    exec_prepared("DELETE FROM employees WHERE id=?;", { Bind::Int_(id) });
    std::cout << "  - Deleted.\n";
}

static void employee_menu() {
    while (true) {
        banner("Employees menu");
        std::cout << "  1) Add employee\n"
                     "  2) List employees\n"
                     "  3) Delete employee\n"
                     "  0) Back\n";
        long long c = prompt_int("Choice");
        switch (c) {
            case 1: employee_add();    break;
            case 2: employee_list();   pause_enter(); break;
            case 3: employee_delete(); break;
            case 0: return;
            default: std::cout << "  ! Unknown option.\n";
        }
    }
}

// ============================================================================
//  4f. Courses
// ============================================================================

static void course_add() {
    banner("New course");
    std::string name      = prompt_str("Name");
    std::string info      = prompt_str("Description / syllabus");
    std::string exam_info = prompt_str("Exam info");
    exec_prepared(
        "INSERT INTO courses(name, info, exam_info) VALUES(?, ?, ?);",
        { Bind::Text_(name), Bind::Text_(info), Bind::Text_(exam_info) });
    std::cout << "  + Course saved.\n";
}

static void course_list() {
    banner("Courses");
    std::cout << std::left
              << std::setw(5)  << "ID"
              << std::setw(25) << "Name"
              << "Info\n";
    std::cout << std::string(70, '-') << "\n";
    query("SELECT id, name, info FROM courses ORDER BY id;", {},
        [](sqlite3_stmt* s) {
            std::cout << std::left
                      << std::setw(5)  << sqlite3_column_int64(s, 0)
                      << std::setw(25) << col_text(s, 1)
                      << col_text(s, 2) << "\n";
        });
}

static void course_view() {
    long long id = prompt_id("Course ID");
    if (!id) return;
    query("SELECT name, info, exam_info FROM courses WHERE id=?;",
        { Bind::Int_(id) },
        [id](sqlite3_stmt* s) {
            std::cout << "\n  Name:      " << col_text(s, 0) << " (ID " << id << ")\n"
                      << "  Info:      " << col_text(s, 1) << "\n"
                      << "  Exam info: " << col_text(s, 2) << "\n";
        });
    std::cout << "\n  -- Teachers assigned --\n";
    query(
        "SELECT t.id, t.name FROM teacher_courses tc "
        "JOIN teachers t ON t.id = tc.teacher_id WHERE tc.course_id=?;",
        { Bind::Int_(id) },
        [](sqlite3_stmt* s) {
            std::cout << "    [" << sqlite3_column_int64(s, 0) << "] " << col_text(s, 1) << "\n";
        });
}

static void course_delete() {
    long long id = prompt_id("Course ID to delete");
    if (!id) return;
    if (!prompt_yes("Confirm deletion (also drops grades and assignments)")) return;
    exec_prepared("DELETE FROM courses WHERE id=?;", { Bind::Int_(id) });
    std::cout << "  - Deleted.\n";
}

static void course_menu() {
    while (true) {
        banner("Courses menu");
        std::cout << "  1) Add course\n"
                     "  2) List courses\n"
                     "  3) View course\n"
                     "  4) Delete course\n"
                     "  0) Back\n";
        long long c = prompt_int("Choice");
        switch (c) {
            case 1: course_add();    break;
            case 2: course_list();   pause_enter(); break;
            case 3: course_view();   pause_enter(); break;
            case 4: course_delete(); break;
            case 0: return;
            default: std::cout << "  ! Unknown option.\n";
        }
    }
}

// ============================================================================
//  5. Main menu + entry point
// ============================================================================

static void main_menu() {
    while (true) {
        banner("School Management System");
        std::cout << "  1) Buildings\n"
                     "  2) Rooms\n"
                     "  3) Students\n"
                     "  4) Teachers\n"
                     "  5) Employees\n"
                     "  6) Courses\n"
                     "  0) Quit\n";
        long long c = prompt_int("Choice");
        switch (c) {
            case 1: building_menu(); break;
            case 2: room_menu();     break;
            case 3: student_menu();  break;
            case 4: teacher_menu();  break;
            case 5: employee_menu(); break;
            case 6: course_menu();   break;
            case 0: return;
            default: std::cout << "  ! Unknown option.\n";
        }
    }
}

int main() {
    // Open (or create) the database file next to the executable.
    if (sqlite3_open("school.db", &g_db) != SQLITE_OK) {
        std::cerr << "Cannot open database: " << sqlite3_errmsg(g_db) << "\n";
        return 1;
    }
    init_db();

    std::cout << "Welcome to the School Management System.\n"
                 "Data is stored in 'school.db' in the working directory.\n";
    main_menu();

    sqlite3_close(g_db);
    std::cout << "Goodbye!\n";
    return 0;
}
