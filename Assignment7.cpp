/*
 * Name of program : Assignment7.cpp
 * Description     : Connects to a MySQL database, creates the five tables from
 *                   Assignment7SQLTables.zip (student, faculty, course,
 *                   offering, enrollment) with a 7 added to each table name
 *                   (e.g., Course7) so they do not clash with the Lab 12
 *                   tables, then runs the 12 SQL queries from the assignment.
 *                   For each query it prints the query number, the query
 *                   description, and the results in table format.
 * Inputs          : Command line: host user password database [tablesFolder]
 *                   The five table files (student.SQL, faculty.SQL, course.SQL,
 *                   offering.SQL, enrollment.SQL) inside tablesFolder
 *                   (default folder name: Assignment7_SQL_tables).
 * Output          : Printed to the console: for each of the 12 queries, its
 *                   number, its description, and a text table of the results
 *                   (queries 10 and 12 also show the updated Student7 table).
 * Collaborators   : Claude (AI) wrote the original code. The revision was
 *                   specified by Baylie Stith and ChatGPT and implemented by
 *                   Claude.
 * Other sources   : MySQL C API documentation (mysql_* and mysql_stmt_*
 *                   functions); ChatGPT (ideas for the revision).
 * Author          : Baylie Stith
 * Creation date   : 11/24/2026
 * Revised         : 11/30/2026 (error handling, unique_ptr, prepared statements)
 *
 * HOW TO BUILD (Linux):
 *   g++ -std=c++17 Assignment7.cpp -o Assignment7 $(mysql_config --cflags --libs)
 *   (on MariaDB systems use mariadb_config in place of mysql_config)
 * HOW TO RUN:
 *   ./Assignment7 localhost myuser mypassword mydatabase
 * ===========================================================================
 */

#include <mysql.h>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <memory>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// [REVISED - improvements by Baylie Stith and ChatGPT]
// Deleters. A unique_ptr needs to know how to free what it owns. Each of the
// three small structs below defines operator() that frees one kind of MySQL
// handle. unique_ptr calls it automatically when the pointer goes out of
// scope, even if an exception was thrown, so nothing leaks.
// ---------------------------------------------------------------------------
struct MysqlCloser {                                            // frees a database connection
    void operator()(MYSQL* p) const { if (p) mysql_close(p); }  // close it only if it is not null
};
struct StmtCloser {                                             // frees a prepared statement
    void operator()(MYSQL_STMT* p) const { if (p) mysql_stmt_close(p); }  // close if not null
};
struct ResultFreer {                                            // frees a stored result set
    void operator()(MYSQL_RES* p) const { if (p) mysql_free_result(p); }  // free if not null
};

// ---------------------------------------------------------------------------
// [ORIGINAL - written by Claude]
// ResultTable: holds the column headers and rows of one query result and
// prints them as a bordered text table. Walkthrough of the lines:
//   - addHeader / addRow append one header name or one row of text cells.
//   - print() first measures each column (the longest cell or header), then
//     prints a border line, the header row, a border line, every data row,
//     a closing border line, and finally how many rows there were.
//   - printBorder() prints a line like +-----+---+ using the column widths.
//   - printRow() prints one row like | text | text | padded to the widths.
// ---------------------------------------------------------------------------
class ResultTable {
public:
    void addHeader(const std::string& name) { headers_.push_back(name); }               // save one column name
    void addRow(const std::vector<std::string>& row) { rows_.push_back(row); }          // save one row of cells

    void print(std::ostream& out) const {
        std::vector<size_t> widths(headers_.size());       // one width per column
        for (size_t c = 0; c < headers_.size(); ++c) {     // go through each column
            widths[c] = headers_[c].size();                // start with the header's length
            for (const auto& row : rows_)                  // check every row's cell in this column
                widths[c] = std::max(widths[c], row[c].size());  // keep the longest
        }
        printBorder(out, widths);                          // top border
        printRow(out, headers_, widths);                   // column names
        printBorder(out, widths);                          // line under the header
        for (const auto& row : rows_) printRow(out, row, widths);  // all the data rows
        printBorder(out, widths);                          // bottom border
        out << rows_.size() << " row(s)\n";                // how many rows were returned
    }

private:
    static void printBorder(std::ostream& out, const std::vector<size_t>& widths) {
        out << '+';                                        // left corner
        for (size_t w : widths) out << std::string(w + 2, '-') << '+';  // dashes for each column (+2 for spaces)
        out << '\n';                                       // end the line
    }
    static void printRow(std::ostream& out, const std::vector<std::string>& cells,
                         const std::vector<size_t>& widths) {
        out << '|';                                        // left edge
        for (size_t c = 0; c < cells.size(); ++c)          // each cell in the row
            out << ' ' << std::left << std::setw(static_cast<int>(widths[c])) << cells[c] << " |";  // pad to width, then divider
        out << '\n';                                       // end the line
    }

    std::vector<std::string> headers_;                     // the column names
    std::vector<std::vector<std::string>> rows_;           // the data, row by row, all as text
};

// ---------------------------------------------------------------------------
// [REVISED - improvements by Baylie Stith and ChatGPT]
// (follows the MySQL C API documentation for mysql_stmt_* prepared statements)
// PreparedStatement: one server-side prepared statement. The SQL has ?
// placeholders and the values are sent separately, so a value can never be
// read as SQL (this prevents SQL injection). Walkthrough:
//   - The constructor creates the statement handle (owned by a unique_ptr)
//     and asks the server to prepare the SQL; on failure it throws.
//   - execute() checks the number of values matches the number of ?, binds
//     each value as a string, runs the statement, and then either reads the
//     rows back (a SELECT) or records how many rows changed (INSERT/UPDATE).
//   - describe() builds an error message with MySQL's text and error number.
// ---------------------------------------------------------------------------
class PreparedStatement {
public:
    PreparedStatement(MYSQL* conn, const std::string& sql) : stmt_(mysql_stmt_init(conn)) {  // make the statement handle
        if (!stmt_) throw std::runtime_error("Could not create prepared statement");         // null means out of memory
        if (mysql_stmt_prepare(stmt_.get(), sql.c_str(), sql.size()))                        // ask the server to parse the SQL
            throw std::runtime_error(describe("Prepare failed") + "\nStatement: " + sql);    // non-zero means a SQL problem
    }

    bool execute(const std::vector<std::string>& params, ResultTable& table) {
        if (mysql_stmt_param_count(stmt_.get()) != params.size())                            // number of ? must match number of values
            throw std::runtime_error("Wrong number of parameter values for statement");

        std::vector<MYSQL_BIND> in(params.size());                  // one binding record per input value
        std::vector<unsigned long> inLengths(params.size());        // the length of each input value
        for (size_t i = 0; i < params.size(); ++i) {                // fill in each binding
            std::fill_n(reinterpret_cast<char*>(&in[i]), sizeof(MYSQL_BIND), 0);  // zero the record first (API requirement)
            inLengths[i] = static_cast<unsigned long>(params[i].size());          // remember the value's length
            in[i].buffer_type = MYSQL_TYPE_STRING;                  // send it as a string; MySQL converts to the column type
            in[i].buffer = const_cast<char*>(params[i].c_str());    // where the characters are
            in[i].buffer_length = inLengths[i];                     // how many characters
            in[i].length = &inLengths[i];                           // pointer to the length (API requirement)
        }
        if (!params.empty() && mysql_stmt_bind_param(stmt_.get(), in.data()))  // attach the values to the ? marks
            throw std::runtime_error(describe("Binding values failed"));
        if (mysql_stmt_execute(stmt_.get()))                        // run the statement on the server
            throw std::runtime_error(describe("Execute failed"));

        std::unique_ptr<MYSQL_RES, ResultFreer> meta(mysql_stmt_result_metadata(stmt_.get()));  // describes the result columns
        if (!meta) {                                                // no metadata means it was not a SELECT
            affected_ = mysql_stmt_affected_rows(stmt_.get());      // record how many rows were inserted/updated
            return false;                                           // tell the caller there is no table to print
        }

        unsigned int n = mysql_num_fields(meta.get());              // number of columns in the result
        MYSQL_FIELD* fields = mysql_fetch_fields(meta.get());       // the column descriptions
        for (unsigned int i = 0; i < n; ++i) table.addHeader(fields[i].name);  // save each column name as a header

        const size_t kBufSize = 1024;                               // max characters kept per cell (longer values are cut off)
        std::vector<MYSQL_BIND> out(n);                             // one binding record per output column
        std::vector<std::vector<char>> buffers(n, std::vector<char>(kBufSize));  // a text buffer per column
        std::vector<unsigned long> lengths(n);                      // actual length of each fetched value
        std::vector<char> nullFlags(n);                             // 1 if the fetched value is NULL
        for (unsigned int i = 0; i < n; ++i) {                      // fill in each output binding
            std::fill_n(reinterpret_cast<char*>(&out[i]), sizeof(MYSQL_BIND), 0);  // zero the record first
            out[i].buffer_type = MYSQL_TYPE_STRING;                 // ask for every column back as text
            out[i].buffer = buffers[i].data();                      // where MySQL should write the text
            out[i].buffer_length = kBufSize;                        // size of that space
            out[i].length = &lengths[i];                            // where MySQL writes the real length
            out[i].is_null = reinterpret_cast<decltype(out[i].is_null)>(&nullFlags[i]);  // where MySQL writes the NULL flag
        }
        if (mysql_stmt_bind_result(stmt_.get(), out.data()))        // attach those buffers to the result columns
            throw std::runtime_error(describe("Binding results failed"));
        if (mysql_stmt_store_result(stmt_.get()))                   // download all rows to the client
            throw std::runtime_error(describe("Storing results failed"));

        int rc;                                                     // return code of each fetch
        while ((rc = mysql_stmt_fetch(stmt_.get())) == 0 || rc == MYSQL_DATA_TRUNCATED) {  // loop once per row
            std::vector<std::string> cells;                         // the cells of this row
            for (unsigned int i = 0; i < n; ++i) {                  // each column
                if (nullFlags[i]) cells.push_back("NULL");          // show NULL as the word NULL
                else cells.emplace_back(buffers[i].data(), std::min<size_t>(lengths[i], kBufSize));  // text, capped at buffer size
            }
            table.addRow(cells);                                    // add the finished row to the table
        }
        if (rc != MYSQL_NO_DATA) throw std::runtime_error(describe("Fetching rows failed"));  // anything but "no more rows" is an error
        return true;                                                // tell the caller there is a table to print
    }

    unsigned long long rowsAffected() const { return affected_; }   // rows changed by the last INSERT/UPDATE

private:
    std::string describe(const std::string& what) const {           // build a readable error message
        return what + ": " + mysql_stmt_error(stmt_.get()) + " (error " +
               std::to_string(mysql_stmt_errno(stmt_.get())) + ")";  // MySQL's text plus its error number
    }

    std::unique_ptr<MYSQL_STMT, StmtCloser> stmt_;                  // the statement handle, freed automatically
    unsigned long long affected_ = 0;                               // rows affected by the last non-SELECT
};

// ---------------------------------------------------------------------------
// [ORIGINAL - written by Claude] (the class, the connection steps, and the
//   idea of one run() that returns a table)
// [REVISED - improvements by Baylie Stith and ChatGPT]
//   (the unique_ptr connection handle, error messages with MySQL error
//   numbers, execute(), and run() using prepared statements)
// Database: owns the MySQL connection. Walkthrough:
//   - The constructor starts a connection object and connects with the host,
//     user, password, and database name; if either step fails it throws an
//     error that says what failed.
//   - Copying is deleted because one connection must not be shared by copies.
//   - execute() runs plain SQL (used to load the table files) and throws a
//     detailed error if MySQL rejects it.
//   - run() runs a prepared statement with values (used for the 12 queries).
// ---------------------------------------------------------------------------
class Database {
public:
    Database(const std::string& host, const std::string& user,
             const std::string& password, const std::string& dbName)
        : conn_(mysql_init(nullptr)) {                              // create the connection object
        if (!conn_) throw std::runtime_error("mysql_init failed (out of memory?)");  // null means it could not be created
        if (!mysql_real_connect(conn_.get(), host.c_str(), user.c_str(), password.c_str(),
                                dbName.c_str(), 0, nullptr, 0))     // try to log in to the server
            throw std::runtime_error("Could not connect to database '" + dbName + "' on " +
                                     host + " as " + user + ": " + mysql_error(conn_.get()) +
                                     " (error " + std::to_string(mysql_errno(conn_.get())) + ")");  // say exactly what failed
    }

    Database(const Database&) = delete;                             // no copying a connection
    Database& operator=(const Database&) = delete;                  // no assigning a connection

    void execute(const std::string& sql) {                          // run plain SQL with no values
        if (mysql_query(conn_.get(), sql.c_str()))                  // non-zero means MySQL rejected it
            throw std::runtime_error(std::string("SQL error: ") + mysql_error(conn_.get()) +
                                     " (error " + std::to_string(mysql_errno(conn_.get())) +
                                     ")\nStatement: " + sql);       // include the bad statement in the message
        std::unique_ptr<MYSQL_RES, ResultFreer> res(mysql_store_result(conn_.get()));  // discard any result so the connection stays usable
    }

    bool run(const std::string& sql, const std::vector<std::string>& params,
             ResultTable& table, unsigned long long& affected) {    // run a prepared statement with values
        PreparedStatement stmt(conn_.get(), sql);                   // prepare it
        bool isSelect = stmt.execute(params, table);                // run it; true if it returned rows
        affected = stmt.rowsAffected();                             // pass back how many rows changed
        return isSelect;                                            // tell the caller which kind it was
    }

private:
    std::unique_ptr<MYSQL, MysqlCloser> conn_;                      // the connection, closed automatically
};

// ---------------------------------------------------------------------------
// [ORIGINAL - written by Claude] (renaming, splitting, and loading the files)
// [REVISED - improvements by Baylie Stith and ChatGPT]
//   (clearer missing-file message; statements run through Database::execute)
// TableLoader: reads the five .SQL files, adds a 7 to each table name, and
// runs the statements to create and fill the tables. Walkthrough:
//   - createAll() lists the five file names and loads each one.
//   - addSuffix() uses a regular expression to find a table name that comes
//     right after "TABLE IF EXISTS", "CREATE TABLE", or "INSERT INTO" and
//     adds a 7 to it ("$&7" means: the matched text, then a 7).
//   - trim() removes spaces, tabs, and line breaks from both ends of a string.
//   - loadFile() reads a whole file, splits it at each semicolon into
//     separate statements, skips empty pieces, renames the tables, and runs
//     each statement.
// ---------------------------------------------------------------------------
class TableLoader {
public:
    TableLoader(Database& db, const std::string& folder) : db_(db), folder_(folder) {}  // remember the database and folder

    void createAll() {
        const char* files[] = {"student.SQL", "faculty.SQL", "course.SQL",
                               "offering.SQL", "enrollment.SQL"};   // the five files, in load order
        for (const char* f : files) loadFile(f);                    // load each one
    }

private:
    static std::string addSuffix(const std::string& sql) {
        static const std::regex pattern(
            "(TABLE IF EXISTS |CREATE TABLE |INSERT INTO )"
            "(Student|Faculty|Course|Offering|Enrollment)\\b",
            std::regex::icase);                                     // match the table name after these phrases, ignoring case
        return std::regex_replace(sql, pattern, "$&7");             // put a 7 after each matched name
    }

    static std::string trim(const std::string& s) {
        size_t a = s.find_first_not_of(" \t\r\n");                  // first real character
        if (a == std::string::npos) return "";                      // all whitespace: return empty
        size_t b = s.find_last_not_of(" \t\r\n");                   // last real character
        return s.substr(a, b - a + 1);                              // the text between them
    }

    void loadFile(const std::string& name) {
        std::ifstream in(folder_ + "/" + name);                     // open the file inside the tables folder
        if (!in) throw std::runtime_error("Cannot open table file " + folder_ + "/" + name +
                                          " (is the tables folder next to the program?)");  // helpful message if missing
        std::stringstream buffer;                                   // holds the whole file's text
        buffer << in.rdbuf();                                       // read the entire file into it
        std::stringstream parts(buffer.str());                      // a stream we can split at semicolons
        std::string stmt;                                           // one SQL statement at a time
        while (std::getline(parts, stmt, ';')) {                    // each piece ends at a semicolon
            stmt = trim(stmt);                                      // clean up spaces and line breaks
            if (stmt.empty()) continue;                             // skip empty pieces (e.g., after the last ;)
            db_.execute(addSuffix(stmt));                           // rename the tables, then run it
        }
    }

    Database& db_;                                                  // the database to load into
    std::string folder_;                                            // folder holding the .SQL files
};

// ---------------------------------------------------------------------------
// [REVISED - improvements by Baylie Stith and ChatGPT]
// Step: one SQL statement together with its ? values. For INSERT/UPDATE steps,
// expectedAffected is how many rows should change (-1 means do not check) and
// mismatchNote is the message printed if the real count is different.
// ---------------------------------------------------------------------------
struct Step {
    std::string sql;                       // the SQL text, with ? where values go
    std::vector<std::string> params;       // the values for the ? marks, in order
    int expectedAffected = -1;             // expected changed rows, or -1 for no check
    std::string mismatchNote;              // message shown if the count is not as expected
};

// ---------------------------------------------------------------------------
// [ORIGINAL - written by Claude] (query number, description, printing results)
// [REVISED - improvements by Baylie Stith and ChatGPT]
//   (works with Step values and prints a note when the changed-row count is
//   not what was expected)
// Query: one numbered assignment query. run() prints "number. description",
// then runs each step: a SELECT prints its table; an INSERT/UPDATE prints how
// many rows it affected, plus a note if that was not the expected number.
// ---------------------------------------------------------------------------
class Query {
public:
    Query(int number, std::string description, std::vector<Step> steps)
        : number_(number), description_(std::move(description)), steps_(std::move(steps)) {}  // store the three parts

    void run(Database& db, std::ostream& out) const {
        out << number_ << ". " << description_ << "\n";             // e.g., "1. Retrieve all students..."
        for (const auto& step : steps_) {                           // run each step in order
            ResultTable table;                                      // will hold rows if this is a SELECT
            unsigned long long affected = 0;                        // will hold changed-row count otherwise
            if (db.run(step.sql, step.params, table, affected)) {   // true means it was a SELECT
                table.print(out);                                   // show the results as a table
            } else {                                                // INSERT or UPDATE
                out << "OK (" << affected << " row(s) affected)\n"; // say how many rows changed
                if (step.expectedAffected >= 0 &&
                    affected != static_cast<unsigned long long>(step.expectedAffected))  // not what we expected?
                    out << "Note: " << step.mismatchNote << "\n";   // explain the mismatch
            }
        }
        out << "\n";                                                // blank line between queries
    }

    int number() const { return number_; }                          // used in error messages

private:
    int number_;                                                    // 1 to 12
    std::string description_;                                       // the assignment's wording
    std::vector<Step> steps_;                                       // one or more SQL steps
};

// ---------------------------------------------------------------------------
// [ORIGINAL - written by Claude] (the 12 queries and their descriptions)
// [REVISED - improvements by Baylie Stith and ChatGPT]
//   (values passed as ? parameters; cutoff year for Query 3 computed from
//   2025 and 15; duplicate check in Query 10; one-row check in Query 12)
// QueryCatalog: builds the 12 queries in order. Notes on specific queries:
//   Q3  - "more than 15 years as of 2025" means hired in 2010 or earlier, so
//         the year is computed (2025 - 15) rather than typed.
//   Q6  - second-highest GPA = the largest GPA that is below the overall max.
//   Q7  - people whose first and last name appear in both tables.
//   Q8  - LEFT JOIN keeps students with zero enrollments (count shows 0).
//   Q9  - sort salaries high to low and keep the first three.
//   Q10 - inserts ALICE SMITH only if no student with that number exists.
//   Q11 - NOT EXISTS finds students with no matching Enrollment7 rows.
//   Q12 - updates BOB NORBERT; expects exactly 1 row to change. The zip
//         66204 is a placeholder because the assignment gives no zip.
// ---------------------------------------------------------------------------
class QueryCatalog {
public:
    QueryCatalog() {
        const int kReferenceYear = 2025;                            // the assignment says "as of 2025"
        const int kYearsEmployed = 15;                              // "more than 15 years"
        const std::string cutoffYear = std::to_string(kReferenceYear - kYearsEmployed);  // 2010

        add("Retrieve all student information for those whose major is 'IS' from the Student table.",
            {{"SELECT * FROM Student7 WHERE StdMajor = ?", {"IS"}}});
        add("Retrieve the student numbers (StdNo) of students who have enrolled in more than two courses from the Enrollment table.",
            {{"SELECT StdNo FROM Enrollment7 GROUP BY StdNo HAVING COUNT(*) > ?", {"2"}}});
        add("List the first and last names of all professors from the Faculty table who have been employed for more than 15 years as of 2025, including those hired in 2010 or earlier.",
            {{"SELECT FacFirstName, FacLastName FROM Faculty7 WHERE YEAR(FacHireDate) <= ?",
              {cutoffYear}}});
        add("Retrieve all course numbers from the Offering table that were offered in Summer 2020.",
            {{"SELECT CourseNo FROM Offering7 WHERE OffTerm = ? AND OffYear = ?",
              {"SUMMER", "2020"}}});
        add("List the first and last names of all professors from the Faculty table who live in Zip code 98114.",
            {{"SELECT FacFirstName, FacLastName FROM Faculty7 WHERE FacZipCode LIKE ?",
              {"98114%"}}});
        add("Retrieve the second-highest GPA from the Student table.",
            {{"SELECT MAX(StdGPA) AS SecondHighestGPA FROM Student7 "
              "WHERE StdGPA < (SELECT MAX(StdGPA) FROM Student7)", {}}});
        add("Retrieve the first and last names of individuals who appear in both the Student and Faculty tables.",
            {{"SELECT s.StdFirstName, s.StdLastName FROM Student7 s JOIN Faculty7 f "
              "ON s.StdFirstName = f.FacFirstName AND s.StdLastName = f.FacLastName", {}}});
        add("Retrieve the student number (StdNo), first and last names, and the number of selected courses from the Student and Enrollment tables.",
            {{"SELECT s.StdNo, s.StdFirstName, s.StdLastName, COUNT(e.OfferNo) AS NumCourses "
              "FROM Student7 s LEFT JOIN Enrollment7 e ON s.StdNo = e.StdNo "
              "GROUP BY s.StdNo, s.StdFirstName, s.StdLastName", {}}});
        add("Retrieve the first and last names of professors, along with their salaries, for the top three highest-paid professors from the Faculty table.",
            {{"SELECT FacFirstName, FacLastName, FacSalary FROM Faculty7 "
              "ORDER BY FacSalary DESC LIMIT 3", {}}});
        add("Insert a junior CS student named ALICE SMITH from TOPEKA, KS, Zip 66610-1234, with student number 888-88-8888 and a GPA of 3.85 into the Student table. Then display the updated table using SELECT * FROM Student.",
            {{"INSERT INTO Student7 (StdNo, StdFirstName, StdLastName, StdCity, StdState, "
              "StdZip, StdMajor, StdClass, StdGPA) "
              "SELECT ?, ?, ?, ?, ?, ?, ?, ?, ? FROM DUAL "
              "WHERE NOT EXISTS (SELECT 1 FROM Student7 WHERE StdNo = ?)",
              {"888-88-8888", "ALICE", "SMITH", "TOPEKA", "KS", "66610-1234", "CS", "JR",
               "3.85", "888-88-8888"},
              1, "student 888-88-8888 already exists, so nothing was inserted."},
             {"SELECT * FROM Student7", {}}});
        add("Retrieve all student information from the Student table for students who do not have any enrollment records in the Enrollment table.",
            {{"SELECT * FROM Student7 s WHERE NOT EXISTS "
              "(SELECT 1 FROM Enrollment7 e WHERE e.StdNo = s.StdNo)", {}}});
        add("Student BOB NORBERT has moved to Overland Park, Kansas (KS). Update the StdCity and StdZip fields in the Student table to reflect this change, and then display the updated table using SELECT * FROM Student.",
            {{"UPDATE Student7 SET StdCity = ?, StdState = ?, StdZip = ? "
              "WHERE StdFirstName = ? AND StdLastName = ?",
              {"OVERLAND PARK", "KS", "66204", "BOB", "NORBERT"},
              1, "expected exactly 1 student (BOB NORBERT) to change; none or several did."},
             {"SELECT * FROM Student7", {}}});
    }

    const std::vector<Query>& all() const { return queries_; }      // give the app the list of queries

private:
    void add(const std::string& description, std::vector<Step> steps) {
        queries_.emplace_back(static_cast<int>(queries_.size()) + 1, description,
                              std::move(steps));                    // number it 1, 2, 3, ... automatically
    }
    std::vector<Query> queries_;                                    // the 12 queries, in order
};

// ---------------------------------------------------------------------------
// [ORIGINAL - written by Claude] (connect, create tables, run queries)
// [REVISED - improvements by Baylie Stith and ChatGPT]
//   (each query runs in its own try/catch and failures are counted)
// Assignment7App: ties everything together. run() connects (throws if that
// fails), creates the tables (throws if a file is bad), then runs the 12
// queries. If one query fails, its error is printed and the next query still
// runs. It returns how many queries failed.
// ---------------------------------------------------------------------------
class Assignment7App {
public:
    Assignment7App(std::string host, std::string user, std::string password,
                   std::string dbName, std::string folder)
        : host_(std::move(host)), user_(std::move(user)), password_(std::move(password)),
          dbName_(std::move(dbName)), folder_(std::move(folder)) {}  // store the connection settings

    int run() {
        Database db(host_, user_, password_, dbName_);              // connect (throws if it cannot)
        TableLoader(db, folder_).createAll();                       // create and fill the five tables
        QueryCatalog catalog;                                       // build the 12 queries
        int failures = 0;                                           // count of failed queries
        for (const auto& q : catalog.all()) {                       // go through the queries in order
            try {
                q.run(db, std::cout);                               // run and print this query
            } catch (const std::exception& e) {                     // something went wrong in this query
                std::cout << "Query " << q.number() << " failed: " << e.what() << "\n\n";  // say which and why
                ++failures;                                         // count it and keep going
            }
        }
        return failures;                                            // 0 means everything worked
    }

private:
    std::string host_, user_, password_, dbName_, folder_;          // the settings from the command line
};

// ---------------------------------------------------------------------------
// [ORIGINAL - written by Claude] (argument handling, creating and running the app)
// [REVISED - improvements by Baylie Stith and ChatGPT]
//   (exit codes: 0 = all good, 1 = fatal error, 2 = some queries failed)
// main: checks that at least host, user, password, and database were given,
// picks the tables folder (the fifth argument, or the default name), creates
// the app, and runs it. Any error that escapes is printed as a fatal error.
// ---------------------------------------------------------------------------
int main(int argc, char* argv[]) {
    if (argc < 5) {                                                 // need program name + 4 arguments
        std::cerr << "Usage: " << argv[0]
                  << " host user password database [tablesFolder]\n";  // show how to run it
        return 1;                                                   // exit with an error
    }
    std::string folder = (argc > 5) ? argv[5] : "Assignment7_SQL_tables";  // optional folder argument
    try {
        Assignment7App app(argv[1], argv[2], argv[3], argv[4], folder);  // build the app from the arguments
        return app.run() == 0 ? 0 : 2;                              // 0 if all queries worked, 2 if any failed
    } catch (const std::exception& e) {                             // connection or table-file failure
        std::cerr << "Fatal error: " << e.what() << "\n";           // print the reason
        return 1;                                                   // exit with an error
    }
}