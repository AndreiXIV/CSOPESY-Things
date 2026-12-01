// CSOPESY MO2 - Multitasking OS with Demand Paging
// Based on the group's MO1 implementation.

#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <thread>
#include <mutex>
#include <atomic>
#include <random>
#include <chrono>
#include <ctime>
#include <algorithm>
#include <filesystem>
#include <cstdint>
#include <limits>
#include <cctype>
#include <cstdio>

using namespace std;

/* CONFIGURATION */
int numCpu = 4;
string schedulerType = "rr";
unsigned long long quantumCycles = 5;
unsigned long long batchFreq = 1;
unsigned long long minIns = 1000;
unsigned long long maxIns = 2000;
unsigned long long delayPerExec = 0;
int tickMs = 50;
unsigned long long cyclesPerTick = 10;

unsigned long long maxOverallMem = 16384;
unsigned long long memPerFrame = 256;
unsigned long long minMemPerProc = 4096;
unsigned long long maxMemPerProc = 8192;

/* PROCESS INSTRUCTIONS */
enum InstructionType { PRINT, DECLARE, ADD, SUBTRACT, SLEEP, FOR, READ, WRITE };

struct Operand {
    bool isVar = false;
    string name;
    int value = 0;
};

struct Instruction {
    InstructionType type = PRINT;
    string var;
    Operand a, b;
    int sleepTicks = 0;
    vector<Instruction> body;
    int repeats = 0;
    string printText;
    unsigned int address = 0;
};

/* PROCESS REPRESENTATION */
enum ProcessState { READY, RUNNING, SLEEPING, FINISHED, SHUTDOWN };

struct Frame {
    const vector<Instruction>* list;
    size_t index;
    int repeatsLeft;
};

struct Process {
    string name;
    int id = 0;
    string createdAt, finishedAt;
    unsigned long long totalLines = 0;
    unsigned long long executedLines = 0;

    vector<Instruction> instructions;
    bool generated = false;
    bool customInstructions = false;
    vector<Frame> stack;

    map<string, uint16_t> variables;
    map<string, unsigned int> variableAddresses;
    unsigned int nextVariableAddress = 0;
    vector<string> logs;

    unsigned long long memorySize = 0;
    unsigned long long pageCount = 0;
    vector<vector<unsigned char>> virtualPages;
    vector<int> pageFrames;
    vector<bool> pageOnDisk;
    bool memoryViolation = false;
    string violationAddress;
    string violationTime;

    ProcessState state = READY;
    int core = -1;
    unsigned long long delayLeft = 0;
    unsigned long long quantumUsed = 0;
    unsigned long long wakeTick = 0;
};

/* PHYSICAL MEMORY */
struct MemoryFrame {
    int processId = -1;
    unsigned long long pageNumber = 0;
    unsigned long long lastUsed = 0;
    bool occupied = false;
};

mutex osMutex;
vector<Process*> allProcesses;
map<string, Process*> processByName;
deque<Process*> readyQueue;
vector<Process*> sleepingProcesses;
vector<Process*> cores;
vector<MemoryFrame> physicalFrames;

unsigned long long cpuTicks = 0;
unsigned long long ticksSinceBatch = 0;
unsigned long long memoryClock = 0;
unsigned long long pagesPagedIn = 0;
unsigned long long pagesPagedOut = 0;
unsigned long long idleCpuTicks = 0;
unsigned long long activeCpuTicks = 0;
int nextProcessId = 1;
int generatedCount = 0;

atomic<bool> osRunning(false);
atomic<bool> generating(false);
bool initialized = false;
thread cpuThread;
mt19937 rng(random_device{}());

const string BACKING_STORE = "csopesy-backing-store.txt";

/* HELPERS */
unsigned long long randomInt(unsigned long long low, unsigned long long high) {
    if (low >= high) return low;
    uniform_int_distribution<unsigned long long> dist(low, high);
    return dist(rng);
}

string timestamp() {
    time_t now = time(nullptr);
    tm* local = localtime(&now);
    char buffer[32];
    strftime(buffer, sizeof(buffer), "%m/%d/%Y %I:%M:%S%p", local);
    return buffer;
}

string clockTimestamp() {
    time_t now = time(nullptr);
    tm* local = localtime(&now);
    char buffer[16];
    strftime(buffer, sizeof(buffer), "%H:%M:%S", local);
    return buffer;
}

uint16_t clampUint16(long long value) {
    if (value < 0) return 0;
    if (value > 65535) return 65535;
    return (uint16_t)value;
}

void clearScreen() {
#ifdef _WIN32
    system("cls");
#else
    system("clear");
#endif
}

vector<string> splitWords(const string& line) {
    vector<string> words;
    istringstream in(line);
    string word;
    while (in >> word) words.push_back(word);
    return words;
}

string trim(const string& value) {
    size_t first = value.find_first_not_of(" \t\r\n");
    if (first == string::npos) return "";
    size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool isPowerOfTwo(unsigned long long value) {
    return value != 0 && (value & (value - 1)) == 0;
}

bool parseUnsigned(const string& text, unsigned long long& value) {
    try {
        size_t used = 0;
        value = stoull(text, &used, 0);
        return used == text.size();
    }
    catch (...) {
        return false;
    }
}

unsigned int parseHexAddress(const string& text, bool& valid) {
    valid = false;
    try {
        size_t used = 0;
        unsigned long long value = stoull(text, &used, 16);
        if (used != text.size() || value > numeric_limits<unsigned int>::max()) return 0;
        valid = true;
        return (unsigned int)value;
    }
    catch (...) {
        return 0;
    }
}

/* MEMORY MANAGER */
int findProcessPageFrame(Process* p, unsigned long long page) {
    if (page >= p->pageFrames.size()) return -1;
    return p->pageFrames[page];
}

void writeBackingStore(Process* p, unsigned long long page) {
    ofstream file(BACKING_STORE, ios::app);
    if (!file) return;

    file << "PAGE_OUT process=" << p->name
         << " pid=" << p->id
         << " page=" << page
         << " size=" << p->virtualPages[page].size()
         << " data=";

    for (unsigned char byte : p->virtualPages[page]) {
        file << hex << setw(2) << setfill('0') << (int)byte;
    }
    file << dec << setfill(' ') << endl;
    p->pageOnDisk[page] = true;
    pagesPagedOut++;
}

void restorePageFromBackingStore(Process* p, unsigned long long page) {
    if (!p->pageOnDisk[page]) return;

    ifstream file(BACKING_STORE);
    if (!file) return;

    string line;
    string prefix = "PAGE_OUT process=" + p->name + " pid=" + to_string(p->id) +
                    " page=" + to_string(page) + " ";
    string savedData;
    while (getline(file, line)) {
        if (line.rfind(prefix, 0) == 0) {
            size_t dataPosition = line.find("data=");
            if (dataPosition != string::npos) savedData = line.substr(dataPosition + 5);
        }
    }

    if (!savedData.empty()) {
        for (size_t i = 0; i + 1 < savedData.size() && i / 2 < p->virtualPages[page].size(); i += 2) {
            try {
                p->virtualPages[page][i / 2] = (unsigned char)stoul(savedData.substr(i, 2), nullptr, 16);
            }
            catch (...) {
                break;
            }
        }
    }
}

void loadPageToFrame(Process* p, unsigned long long page, int frameIndex) {
    MemoryFrame& frame = physicalFrames[frameIndex];

    if (frame.occupied) {
        Process* victim = nullptr;
        for (Process* candidate : allProcesses) {
            if (candidate->id == frame.processId) {
                victim = candidate;
                break;
            }
        }

        if (victim != nullptr && frame.pageNumber < victim->pageFrames.size()) {
            writeBackingStore(victim, frame.pageNumber);
            victim->pageFrames[frame.pageNumber] = -1;
        }
    }

    restorePageFromBackingStore(p, page);

    frame.processId = p->id;
    frame.pageNumber = page;
    frame.lastUsed = ++memoryClock;
    frame.occupied = true;
    p->pageFrames[page] = frameIndex;
    p->pageOnDisk[page] = false;
    pagesPagedIn++;

    ofstream file(BACKING_STORE, ios::app);
    if (file) {
        file << "PAGE_IN process=" << p->name
             << " pid=" << p->id
             << " page=" << page
             << " frame=" << frameIndex << endl;
    }
}

bool ensurePage(Process* p, unsigned long long page) {
    if (page >= p->pageCount) return false;

    int frameIndex = findProcessPageFrame(p, page);
    if (frameIndex >= 0) {
        physicalFrames[frameIndex].lastUsed = ++memoryClock;
        return true;
    }

    int freeFrame = -1;
    for (size_t i = 0; i < physicalFrames.size(); i++) {
        if (!physicalFrames[i].occupied) {
            freeFrame = (int)i;
            break;
        }
    }

    if (freeFrame < 0 && !physicalFrames.empty()) {
        unsigned long long oldest = numeric_limits<unsigned long long>::max();
        for (size_t i = 0; i < physicalFrames.size(); i++) {
            if (physicalFrames[i].lastUsed < oldest) {
                oldest = physicalFrames[i].lastUsed;
                freeFrame = (int)i;
            }
        }
    }

    if (freeFrame < 0) return false;
    loadPageToFrame(p, page, freeFrame);
    return true;
}

bool readByte(Process* p, unsigned int address, unsigned char& value) {
    if (address >= p->memorySize) return false;
    unsigned long long page = address / memPerFrame;
    unsigned long long offset = address % memPerFrame;
    if (!ensurePage(p, page)) return false;
    value = p->virtualPages[page][offset];
    return true;
}

bool writeByte(Process* p, unsigned int address, unsigned char value) {
    if (address >= p->memorySize) return false;
    unsigned long long page = address / memPerFrame;
    unsigned long long offset = address % memPerFrame;
    if (!ensurePage(p, page)) return false;
    p->virtualPages[page][offset] = value;
    return true;
}

bool readUint16(Process* p, unsigned int address, uint16_t& value) {
    if (address >= p->memorySize || (unsigned long long)address + 1 >= p->memorySize) return false;
    unsigned char low = 0, high = 0;
    if (!readByte(p, address, low)) return false;
    if (!readByte(p, address + 1, high)) return false;
    value = (uint16_t)(low | ((uint16_t)high << 8));
    return true;
}

bool writeUint16(Process* p, unsigned int address, uint16_t value) {
    if (address >= p->memorySize || (unsigned long long)address + 1 >= p->memorySize) return false;
    if (!writeByte(p, address, (unsigned char)(value & 0xFF))) return false;
    if (!writeByte(p, address + 1, (unsigned char)((value >> 8) & 0xFF))) return false;
    return true;
}

void releaseProcessMemory(Process* p) {
    for (size_t i = 0; i < physicalFrames.size(); i++) {
        if (physicalFrames[i].occupied && physicalFrames[i].processId == p->id) {
            physicalFrames[i] = MemoryFrame();
        }
    }
    p->pageFrames.assign(p->pageCount, -1);
}

/* VARIABLE STORAGE: fixed 64-byte symbol-table segment */
bool declareVariable(Process* p, const string& name, uint16_t value) {
    if (p->variableAddresses.count(name) > 0) {
        p->variables[name] = value;
        return writeUint16(p, p->variableAddresses[name], value);
    }

    if (p->variableAddresses.size() >= 32 || p->nextVariableAddress + 2 > 64) return true;

    unsigned int address = p->nextVariableAddress;
    p->nextVariableAddress += 2;
    p->variableAddresses[name] = address;
    p->variables[name] = value;
    return writeUint16(p, address, value);
}

bool getVariable(Process* p, const string& name, uint16_t& value) {
    if (p->variableAddresses.count(name) == 0) {
        value = 0;
        return true;
    }
    return readUint16(p, p->variableAddresses[name], value);
}

bool setVariable(Process* p, const string& name, uint16_t value) {
    if (p->variableAddresses.count(name) == 0) {
        if (!declareVariable(p, name, value)) return false;
        return true;
    }
    p->variables[name] = value;
    return writeUint16(p, p->variableAddresses[name], value);
}

bool valueOf(Process* p, const Operand& op, uint16_t& value) {
    if (op.isVar) return getVariable(p, op.name, value);
    value = clampUint16(op.value);
    return true;
}

/* INSTRUCTION GENERATION */
const string VAR_NAMES[] = {"x", "y", "z", "a", "b"};

string randomVar() {
    return VAR_NAMES[randomInt(0, 4)];
}

Operand randomOperand() {
    Operand op;
    if (randomInt(0, 1) == 0) {
        op.isVar = true;
        op.name = randomVar();
    }
    else op.value = (int)randomInt(0, 100);
    return op;
}

Instruction randomSimpleInstruction() {
    Instruction ins;
    ins.type = (InstructionType)randomInt(0, 4);
    ins.var = randomVar();

    if (ins.type == PRINT) ins.var = "";
    else if (ins.type == DECLARE) ins.a.value = (int)randomInt(0, 100);
    else if (ins.type == ADD || ins.type == SUBTRACT) {
        ins.a = randomOperand();
        ins.b = randomOperand();
    }
    else if (ins.type == SLEEP) ins.sleepTicks = (int)randomInt(1, 10);
    return ins;
}

vector<Instruction> generateInstructions(unsigned long long count, int depth) {
    vector<Instruction> list;
    while (count > 0) {
        if (depth < 3 && count >= 2 && randomInt(1, 10) == 1) {
            Instruction loop;
            loop.type = FOR;
            loop.repeats = (int)randomInt(2, min(3ULL, count));
            unsigned long long bodySize = randomInt(1, min(10ULL, count / loop.repeats));
            loop.body = generateInstructions(bodySize, depth + 1);
            count -= bodySize * loop.repeats;
            list.push_back(loop);
        }
        else {
            list.push_back(randomSimpleInstruction());
            count--;
        }
    }
    return list;
}

vector<Instruction> generateTestInstructions(unsigned long long count) {
    vector<Instruction> list;
    for (unsigned long long i = 0; i < count; i++) {
        Instruction ins;
        ins.var = "x";
        if (i % 2 == 0) {
            ins.type = PRINT;
            ins.var = "x";
        }
        else {
            ins.type = ADD;
            ins.a.isVar = true;
            ins.a.name = "x";
            ins.b.value = (int)randomInt(1, 10);
        }
        list.push_back(ins);
    }
    return list;
}

/* CUSTOM INSTRUCTION PARSING */
vector<string> splitInstructions(const string& text) {
    vector<string> result;
    string current;
    bool quoted = false;
    int parentheses = 0;

    for (char ch : text) {
        if (ch == '"') quoted = !quoted;
        if (!quoted && ch == '(') parentheses++;
        if (!quoted && ch == ')') parentheses--;
        if (ch == ';' && !quoted && parentheses == 0) {
            result.push_back(trim(current));
            current.clear();
        }
        else current += ch;
    }
    if (!trim(current).empty()) result.push_back(trim(current));
    return result;
}

Operand parseOperand(const string& token) {
    Operand op;
    string value = trim(token);
    unsigned long long number = 0;
    if (parseUnsigned(value, number)) op.value = (int)min(number, 65535ULL);
    else {
        op.isVar = true;
        op.name = value;
    }
    return op;
}

bool parseCustomInstruction(const string& line, Instruction& ins) {
    vector<string> words = splitWords(line);
    if (words.empty()) return false;

    string command = words[0];
    if (command == "DECLARE" && words.size() == 3) {
        ins.type = DECLARE;
        ins.var = words[1];
        ins.a = parseOperand(words[2]);
        if (ins.a.isVar) return false;
        return true;
    }
    if ((command == "ADD" || command == "SUBTRACT") && words.size() == 4) {
        ins.type = command == "ADD" ? ADD : SUBTRACT;
        ins.var = words[1];
        ins.a = parseOperand(words[2]);
        ins.b = parseOperand(words[3]);
        return true;
    }
    if (command == "READ" && words.size() == 3) {
        bool valid = false;
        ins.type = READ;
        ins.var = words[1];
        ins.address = parseHexAddress(words[2], valid);
        return valid;
    }
    if (command == "WRITE" && words.size() == 3) {
        bool valid = false;
        ins.type = WRITE;
        ins.address = parseHexAddress(words[1], valid);
        ins.a = parseOperand(words[2]);
        return valid;
    }
    if (command == "SLEEP" && words.size() == 2) {
        ins.type = SLEEP;
        ins.sleepTicks = stoi(words[1]);
        return ins.sleepTicks >= 0;
    }
    if (command == "PRINT" || line.rfind("PRINT(", 0) == 0) {
        ins.type = PRINT;
        size_t open = line.find('(');
        size_t close = line.rfind(')');
        if (open != string::npos && close > open) {
            ins.printText = trim(line.substr(open + 1, close - open - 1));
            return true;
        }
        if (words.size() == 2) {
            ins.var = words[1];
            return true;
        }
        return false;
    }
    return false;
}

bool parseCustomInstructions(const string& text, vector<Instruction>& instructions) {
    vector<string> parts = splitInstructions(text);
    if (parts.empty() || parts.size() > 50) return false;

    for (const string& part : parts) {
        Instruction ins;
        if (!parseCustomInstruction(part, ins)) return false;
        instructions.push_back(ins);
    }
    return true;
}

/* PROCESS CREATION */
Process* createProcess(const string& name, unsigned long long memorySize,
                       const vector<Instruction>* custom = nullptr) {
    if (memorySize < 64 || memorySize > 65536 || !isPowerOfTwo(memorySize)) return nullptr;

    Process* p = new Process;
    p->name = name;
    p->id = nextProcessId++;
    p->createdAt = timestamp();
    p->memorySize = memorySize;
    p->pageCount = memorySize / memPerFrame;
    if (memorySize % memPerFrame != 0) p->pageCount++;
    p->virtualPages.resize(p->pageCount);
    p->pageFrames.assign(p->pageCount, -1);
    p->pageOnDisk.assign(p->pageCount, false);

    for (size_t i = 0; i < p->pageCount; i++) {
        unsigned long long pageSize = min(memPerFrame, memorySize - i * memPerFrame);
        p->virtualPages[i].assign(pageSize, 0);
    }

    if (custom != nullptr) {
        p->instructions = *custom;
        p->totalLines = p->instructions.size();
        p->customInstructions = true;
        p->generated = true;
        p->stack.push_back({&p->instructions, 0, 1});
    }
    else {
        p->totalLines = randomInt(minIns, maxIns);
    }

    allProcesses.push_back(p);
    processByName[name] = p;
    readyQueue.push_back(p);

    ofstream file(BACKING_STORE, ios::app);
    if (file) file << "CREATE process=" << name << " pid=" << p->id
                  << " memory=" << memorySize << " pages=" << p->pageCount << endl;
    return p;
}

string nextGeneratedName() {
    string name;
    do {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "p%02d", ++generatedCount);
        name = buffer;
    } while (processByName.count(name) > 0);
    return name;
}

/* PROCESS TERMINATION */
void finishProcess(Process* p, bool violation = false) {
    p->state = violation ? SHUTDOWN : FINISHED;
    p->finishedAt = timestamp();
    p->instructions.clear();
    p->stack.clear();
    p->variables.clear();
    p->variableAddresses.clear();
    releaseProcessMemory(p);
}

/* INSTRUCTION EXECUTION */
bool executeInstruction(Process* p, const Instruction& ins, int coreId) {
    uint16_t left = 0, right = 0, value = 0;

    if (ins.type == PRINT) {
        string msg;
        if (!ins.printText.empty()) {
            msg = ins.printText;
            size_t plus = msg.find('+');
            if (plus != string::npos) {
                string variable = trim(msg.substr(plus + 1));
                if (variable.size() >= 2 && variable.front() == '"' && variable.back() == '"')
                    variable = variable.substr(1, variable.size() - 2);
                uint16_t varValue = 0;
                if (!getVariable(p, variable, varValue)) return false;
                msg = trim(msg.substr(0, plus));
                if (msg.size() >= 2 && msg.front() == '"' && msg.back() == '"')
                    msg = msg.substr(1, msg.size() - 2);
                msg += to_string(varValue);
            }
            else if (msg.size() >= 2 && msg.front() == '"' && msg.back() == '"') {
                msg = msg.substr(1, msg.size() - 2);
            }
        }
        else if (!ins.var.empty()) {
            if (!getVariable(p, ins.var, value)) return false;
            msg = "Value from: " + to_string(value);
        }
        else msg = p->name + " is running...";

        p->logs.push_back("(" + timestamp() + ") Core:" + to_string(coreId) + " \"" + msg + "\"");
    }
    else if (ins.type == DECLARE) {
        if (!declareVariable(p, ins.var, clampUint16(ins.a.value))) return false;
    }
    else if (ins.type == ADD || ins.type == SUBTRACT) {
        if (!valueOf(p, ins.a, left) || !valueOf(p, ins.b, right)) return false;
        long long result = ins.type == ADD ? (long long)left + right : (long long)left - right;
        if (!setVariable(p, ins.var, clampUint16(result))) return false;
    }
    else if (ins.type == READ) {
        if (!readUint16(p, ins.address, value)) return false;
        if (!setVariable(p, ins.var, value)) return false;
    }
    else if (ins.type == WRITE) {
        if (!valueOf(p, ins.a, value)) return false;
        if (!writeUint16(p, ins.address, value)) return false;
    }
    else if (ins.type == SLEEP) {
        p->wakeTick = cpuTicks + ins.sleepTicks;
    }
    return true;
}

bool runNextInstruction(Process* p, int coreId, bool& slept) {
    slept = false;
    while (!p->stack.empty()) {
        Frame& top = p->stack.back();

        if (top.index >= top.list->size()) {
            top.repeatsLeft--;
            if (top.repeatsLeft > 0) top.index = 0;
            else p->stack.pop_back();
            continue;
        }

        const Instruction& ins = (*top.list)[top.index];
        top.index++;

        if (ins.type == FOR) {
            p->stack.push_back({&ins.body, 0, ins.repeats});
            continue;
        }

        if (!executeInstruction(p, ins, coreId)) {
            p->memoryViolation = true;
            stringstream address;
            address << "0x" << hex << uppercase << ins.address;
            p->violationAddress = address.str();
            return false;
        }

        p->executedLines++;
        slept = ins.type == SLEEP && ins.sleepTicks > 0;
        return true;
    }
    return true;
}

/* SCHEDULER */
void removeFromCore(int core) {
    if (cores[core] != nullptr) {
        cores[core]->core = -1;
        cores[core] = nullptr;
    }
}

void cpuCycle() {
    for (size_t i = 0; i < sleepingProcesses.size();) {
        Process* p = sleepingProcesses[i];
        if (cpuTicks >= p->wakeTick) {
            p->state = READY;
            readyQueue.push_back(p);
            sleepingProcesses.erase(sleepingProcesses.begin() + i);
        }
        else i++;
    }

    bool anyActive = false;
    for (int c = 0; c < numCpu; c++) {
        Process* p = cores[c];
        if (p == nullptr) continue;
        anyActive = true;

        bool slept = false;
        bool success = true;
        if (p->delayLeft > 0) p->delayLeft--;
        else {
            success = runNextInstruction(p, c, slept);
            p->delayLeft = delayPerExec;
        }
        p->quantumUsed++;

        if (!success && p->memoryViolation) {
            p->violationTime = clockTimestamp();
            string message = "Process " + p->name +
                " shut down due to memory access violation error that occurred at " +
                p->violationTime + ". " + p->violationAddress + " invalid.";
            p->logs.push_back(message);
            finishProcess(p, true);
            removeFromCore(c);
        }
        else if (p->executedLines >= p->totalLines || p->stack.empty()) {
            finishProcess(p);
            removeFromCore(c);
        }
        else if (slept) {
            p->state = SLEEPING;
            p->delayLeft = 0;
            sleepingProcesses.push_back(p);
            removeFromCore(c);
        }
        else if (schedulerType == "rr" && p->quantumUsed >= quantumCycles) {
            p->state = READY;
            readyQueue.push_back(p);
            removeFromCore(c);
        }
    }

    for (int c = 0; c < numCpu; c++) {
        if (cores[c] == nullptr && !readyQueue.empty()) {
            Process* p = readyQueue.front();
            readyQueue.pop_front();

            if (!p->generated) {
                p->instructions = generateTestInstructions(p->totalLines);
                p->stack.push_back({&p->instructions, 0, 1});
                p->generated = true;
            }

            p->state = RUNNING;
            p->core = c;
            p->quantumUsed = 0;
            cores[c] = p;

            // Demand paging: load the first page when the process gets a CPU worker.
            ensurePage(p, 0);
        }
    }

    if (anyActive) activeCpuTicks++;
    else idleCpuTicks++;
    cpuTicks++;
}

void cpuTick() {
    for (unsigned long long i = 0; i < cyclesPerTick; i++) cpuCycle();

    if (generating) {
        ticksSinceBatch++;
        if (ticksSinceBatch >= batchFreq) {
            unsigned long long memorySize = randomInt(minMemPerProc, maxMemPerProc);
            memorySize = min(maxOverallMem, memorySize);
            if (!isPowerOfTwo(memorySize)) {
                unsigned long long rounded = 1;
                while (rounded < memorySize && rounded <= 65536) rounded <<= 1;
                memorySize = min(rounded, maxOverallMem);
            }
            createProcess(nextGeneratedName(), memorySize);
            ticksSinceBatch = 0;
        }
    }
}

void cpuLoop() {
    while (osRunning) {
        {
            lock_guard<mutex> lock(osMutex);
            cpuTick();
        }
        this_thread::sleep_for(chrono::milliseconds(tickMs));
    }
}

/* CONFIGURATION */
bool loadConfig(const string& path) {
    ifstream file(path);
    if (!file) {
        cout << "Error: " << path << " not found." << endl;
        return false;
    }

    string key, value;
    while (file >> key >> value) {
        value.erase(remove(value.begin(), value.end(), '"'), value.end());
        unsigned long long n = 0;
        parseUnsigned(value, n);

        if (key == "num-cpu") numCpu = (int)max(1ULL, min(128ULL, n));
        else if (key == "scheduler") schedulerType = value;
        else if (key == "quantum-cycles") quantumCycles = max(1ULL, n);
        else if (key == "batch-process-freq") batchFreq = max(1ULL, n);
        else if (key == "min-ins") minIns = max(1ULL, n);
        else if (key == "max-ins") maxIns = max(1ULL, n);
        else if (key == "delay-per-exec" || key == "delays-per-exec") delayPerExec = n;
        else if (key == "tick-ms") tickMs = (int)max(1ULL, n);
        else if (key == "cycles-per-tick") cyclesPerTick = max(1ULL, n);
        else if (key == "max-overall-mem") maxOverallMem = n;
        else if (key == "mem-per-frame") memPerFrame = n;
        else if (key == "min-mem-per-proc") minMemPerProc = n;
        else if (key == "max-mem-per-proc") maxMemPerProc = n;
    }

    if (schedulerType != "fcfs" && schedulerType != "rr") {
        cout << "Error: scheduler must be \"fcfs\" or \"rr\"." << endl;
        return false;
    }
    if (minIns > maxIns) swap(minIns, maxIns);

    if (!isPowerOfTwo(maxOverallMem) || maxOverallMem < 64 || maxOverallMem > 65536 ||
        !isPowerOfTwo(memPerFrame) || memPerFrame < 64 || memPerFrame > 65536 ||
        memPerFrame > maxOverallMem ||
        !isPowerOfTwo(minMemPerProc) || !isPowerOfTwo(maxMemPerProc) ||
        minMemPerProc < 64 || maxMemPerProc > 65536 ||
        minMemPerProc > maxMemPerProc || maxMemPerProc > maxOverallMem) {
        cout << "Error: invalid memory configuration. Memory values must be powers of two "
             << "between 64 and 65536 bytes, and frame/process limits must fit overall memory." << endl;
        return false;
    }

    if (maxOverallMem % memPerFrame != 0) {
        cout << "Error: max-overall-mem must be divisible by mem-per-frame." << endl;
        return false;
    }
    return true;
}

/* REPORTING */
void printHeader() {
    cout << "   ____ ____   ___  ____  _____ ______   __" << endl;
    cout << "  / ___/ ___| / _ \\|  _ \\| ____/ ___\\ \\ / /" << endl;
    cout << " | |   \\___ \\| | | | |_) |  _| \\___ \\\\ V /" << endl;
    cout << " | |___ ___) | |_| |  __/| |___ ___) || |" << endl;
    cout << "  \\____|____/ \\___/|_|   |_____|____/ |_|" << endl;
    cout << "--------------------------------------------" << endl;
    cout << "Welcome to CSOPESY Emulator!" << endl << endl;
    cout << "Developers:" << endl;
    cout << "  Balila, Dale" << endl;
    cout << "  Calderon, Gabe" << endl;
    cout << "  Encarnacion, Andrei" << endl << endl;
    cout << "Last updated: 11-30-2026" << endl;
}

unsigned long long usedMemory() {
    unsigned long long used = 0;
    for (const MemoryFrame& frame : physicalFrames) if (frame.occupied) used += memPerFrame;
    return used;
}

string buildReport() {
    ostringstream out;
    int usedCores = 0;
    for (Process* p : cores) if (p != nullptr) usedCores++;

    out << "CPU utilization: " << usedCores * 100 / numCpu << "%" << endl;
    out << "Cores used: " << usedCores << endl;
    out << "Cores available: " << numCpu - usedCores << endl;
    out << "Processes waiting: " << readyQueue.size() + sleepingProcesses.size() << endl;
    out << "--------------------------------------------" << endl;
    out << "Running processes:" << endl;
    for (int c = 0; c < numCpu; c++) {
        Process* p = cores[c];
        if (p == nullptr) continue;
        out << left << setw(12) << p->name << "(" << p->createdAt << ")   "
            << "Core: " << setw(4) << c << p->executedLines << " / " << p->totalLines << endl;
    }
    out << endl << "Finished processes:" << endl;
    for (Process* p : allProcesses) {
        if (p->state == FINISHED || p->state == SHUTDOWN) {
            out << left << setw(12) << p->name << "(" << p->finishedAt << ")   "
                << (p->state == SHUTDOWN ? "Shutdown" : "Finished")
                << "  " << p->executedLines << " / " << p->totalLines << endl;
        }
    }
    out << "--------------------------------------------" << endl;
    return out.str();
}

void showProcessInfo(Process* p) {
    cout << "Process name: " << p->name << endl;
    cout << "ID: " << p->id << endl;
    cout << "Memory: " << p->memorySize << " bytes" << endl;
    cout << "Pages: " << p->pageCount << endl;
    cout << "Resident pages: ";
    int resident = 0;
    for (int frame : p->pageFrames) if (frame >= 0) resident++;
    cout << resident << endl;
    cout << "Logs:" << endl;
    for (const string& log : p->logs) cout << log << endl;
    cout << endl;

    if (p->state == FINISHED) cout << "Finished!" << endl;
    else if (p->state == SHUTDOWN) cout << "Shut down due to memory access violation." << endl;
    else {
        cout << "Current instruction line: " << p->executedLines << endl;
        cout << "Lines of code: " << p->totalLines << endl;
    }
}

void showProcessSmi() {
    unsigned long long used = usedMemory();
    unsigned long long total = maxOverallMem;
    cout << "--------------------------------------------" << endl;
    cout << "| PROCESS-SMI V1.00                         |" << endl;
    cout << "--------------------------------------------" << endl;
    cout << "CPU-Util: " << (numCpu == 0 ? 0 : 100 * activeCpuTicks / max(1ULL, activeCpuTicks + idleCpuTicks)) << "%" << endl;
    cout << "Memory Usage: " << used << " bytes / " << total << " bytes" << endl;
    cout << "Memory Util: " << (total == 0 ? 0 : used * 100 / total) << "%" << endl;
    cout << endl << "Running processes and memory usage:" << endl;
    for (Process* p : allProcesses) {
        if (p->state == FINISHED || p->state == SHUTDOWN) continue;
        unsigned long long resident = 0;
        for (int frame : p->pageFrames) if (frame >= 0) resident += memPerFrame;
        cout << left << setw(16) << p->name << resident << " bytes resident / "
             << p->memorySize << " bytes allocated" << endl;
    }
    cout << "--------------------------------------------" << endl;
}

void showVmstat() {
    unsigned long long used = usedMemory();
    unsigned long long total = maxOverallMem;
    cout << "--------------------------------------------" << endl;
    cout << "              VMSTAT - MEMORY               " << endl;
    cout << "--------------------------------------------" << endl;
    cout << setw(28) << left << "Total memory:" << total << " bytes" << endl;
    cout << setw(28) << left << "Used memory:" << used << " bytes" << endl;
    cout << setw(28) << left << "Free memory:" << total - used << " bytes" << endl;
    cout << setw(28) << left << "Idle CPU ticks:" << idleCpuTicks << endl;
    cout << setw(28) << left << "Active CPU ticks:" << activeCpuTicks << endl;
    cout << setw(28) << left << "Total CPU ticks:" << idleCpuTicks + activeCpuTicks << endl;
    cout << setw(28) << left << "Num paged in:" << pagesPagedIn << endl;
    cout << setw(28) << left << "Num paged out:" << pagesPagedOut << endl;
    cout << endl << "Processes:" << endl;
    for (Process* p : allProcesses) {
        string state;
        if (p->state == READY) state = "READY";
        else if (p->state == RUNNING) state = "RUNNING";
        else if (p->state == SLEEPING) state = "SLEEPING";
        else if (p->state == SHUTDOWN) state = "SHUTDOWN";
        else state = "FINISHED";
        cout << left << setw(16) << p->name << setw(12) << state
             << "Memory: " << p->memorySize << " bytes, pages: " << p->pageCount << endl;
    }
    cout << "--------------------------------------------" << endl;
}

/* PROCESS SCREEN */
void processScreen(Process* p) {
    clearScreen();
    {
        lock_guard<mutex> lock(osMutex);
        showProcessInfo(p);
    }

    while (true) {
        cout << endl << "root:\\> ";
        string line;
        if (!getline(cin, line)) return;
        vector<string> words = splitWords(line);
        if (words.empty()) continue;

        if (words[0] == "process-smi") {
            lock_guard<mutex> lock(osMutex);
            showProcessInfo(p);
        }
        else if (words[0] == "exit") {
            clearScreen();
            printHeader();
            return;
        }
        else cout << "Unknown command. Use 'process-smi' or 'exit'." << endl;
    }
}

/* MAIN MENU */
int main() {
    printHeader();

    while (true) {
        cout << endl << "root:\\> ";
        string line;
        if (!getline(cin, line)) break;
        vector<string> words = splitWords(line);
        if (words.empty()) continue;

        string command = words[0];
        if (command == "exit") break;

        if (!initialized && command != "initialize") {
            cout << "Please run 'initialize' first." << endl;
            continue;
        }

        if (command == "initialize") {
            if (initialized) cout << "Already initialized." << endl;
            else if (loadConfig("config.txt")) {
                physicalFrames.assign(maxOverallMem / memPerFrame, MemoryFrame());
                cores.assign(numCpu, nullptr);
                ofstream backing(BACKING_STORE, ios::trunc);
                if (backing) backing << "CSOPESY MO2 BACKING STORE" << endl;
                initialized = true;
                osRunning = true;
                cpuThread = thread(cpuLoop);
                cout << "Initialized: " << numCpu << " CPU(s), scheduler " << schedulerType
                     << ", quantum " << quantumCycles << ", batch freq " << batchFreq
                     << ", instructions " << minIns << "-" << maxIns
                     << ", delay " << delayPerExec << "." << endl;
                cout << "Memory: " << maxOverallMem << " bytes, frame size: "
                     << memPerFrame << " bytes, frames: " << physicalFrames.size() << "." << endl;
            }
        }
        else if (command == "screen") {
            if (words.size() == 2 && words[1] == "-ls") {
                lock_guard<mutex> lock(osMutex);
                cout << buildReport();
            }
            else if (words.size() == 4 && words[1] == "-s") {
                string name = words[2];
                unsigned long long memorySize = 0;
                if (!parseUnsigned(words[3], memorySize) || memorySize < 64 ||
                    memorySize > 65536 || !isPowerOfTwo(memorySize)) {
                    cout << "Invalid memory allocation. Use a power of 2 from 64 to 65536 bytes." << endl;
                    continue;
                }
                Process* p = nullptr;
                {
                    lock_guard<mutex> lock(osMutex);
                    if (processByName.count(name) > 0) cout << "Process " << name << " already exists." << endl;
                    else if (memorySize > maxOverallMem) cout << "Invalid memory allocation: exceeds max overall memory." << endl;
                    else p = createProcess(name, memorySize);
                }
                if (p != nullptr) processScreen(p);
            }
            else if (words.size() >= 4 && words[1] == "-c") {
                string name = words[2];
                unsigned long long memorySize = 0;
                if (!parseUnsigned(words[3], memorySize) || memorySize < 64 ||
                    memorySize > 65536 || !isPowerOfTwo(memorySize)) {
                    cout << "Invalid memory allocation. Use a power of 2 from 64 to 65536 bytes." << endl;
                    continue;
                }

                size_t firstQuote = line.find('"');
                size_t lastQuote = line.rfind('"');
                if (firstQuote == string::npos || lastQuote <= firstQuote) {
                    cout << "Usage: screen -c <name> <memory_size> \"<instructions>\"" << endl;
                    continue;
                }

                vector<Instruction> custom;
                string instructionText = line.substr(firstQuote + 1, lastQuote - firstQuote - 1);
                if (!parseCustomInstructions(instructionText, custom)) {
                    cout << "Invalid command. Provide 1 to 50 valid semicolon-separated instructions." << endl;
                    continue;
                }

                Process* p = nullptr;
                {
                    lock_guard<mutex> lock(osMutex);
                    if (processByName.count(name) > 0) cout << "Process " << name << " already exists." << endl;
                    else if (memorySize > maxOverallMem) cout << "Invalid memory allocation: exceeds max overall memory." << endl;
                    else p = createProcess(name, memorySize, &custom);
                }
                if (p != nullptr) processScreen(p);
            }
            else if (words.size() >= 3 && words[1] == "-r") {
                string name = words[2];
                Process* p = nullptr;
                {
                    lock_guard<mutex> lock(osMutex);
                    if (processByName.count(name) > 0 &&
                        processByName[name]->state != FINISHED &&
                        processByName[name]->state != SHUTDOWN) p = processByName[name];
                    else if (processByName.count(name) > 0 &&
                             processByName[name]->state == SHUTDOWN) {
                        Process* stopped = processByName[name];
                        cout << "Process " << name << " shut down due to memory access violation error that occurred at "
                             << stopped->violationTime << ". " << stopped->violationAddress << " invalid." << endl;
                    }
                }
                if (p != nullptr) processScreen(p);
                else if (processByName.count(name) == 0) cout << "Process " << name << " not found." << endl;
            }
            else cout << "Usage: screen -s <name> <memory_size> | screen -c <name> <memory_size> \"<instructions>\" | screen -r <name> | screen -ls" << endl;
        }
        else if (command == "scheduler-start") {
            if (generating) cout << "Scheduler is already generating processes." << endl;
            else {
                {
                    lock_guard<mutex> lock(osMutex);
                    ticksSinceBatch = 0;
                }
                generating = true;
                cout << "Scheduler started: a new process every " << batchFreq << " CPU tick(s)." << endl;
            }
        }
        else if (command == "scheduler-stop") {
            if (generating) {
                generating = false;
                cout << "Scheduler stopped generating processes." << endl;
            }
            else cout << "Scheduler is not running." << endl;
        }
        else if (command == "report-util") {
            string report;
            {
                lock_guard<mutex> lock(osMutex);
                report = buildReport();
            }
            ofstream file("csopesy-log.txt");
            file << report;
            file.close();
            cout << "Report generated at " << filesystem::absolute("csopesy-log.txt").string() << "!" << endl;
        }
        else if (command == "process-smi") {
            lock_guard<mutex> lock(osMutex);
            showProcessSmi();
        }
        else if (command == "vmstat") {
            lock_guard<mutex> lock(osMutex);
            showVmstat();
        }
        else cout << "Command not recognized: " << command << endl;
    }

    generating = false;
    osRunning = false;
    if (cpuThread.joinable()) cpuThread.join();

    for (Process* p : allProcesses) delete p;
    return 0;
}
