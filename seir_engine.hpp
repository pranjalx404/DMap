#pragma once

#include <string>
#include <vector>
#include <map>

namespace dmap {

struct DiseasePreset {
    std::string id;
    std::string name;
    double r0;
    double incubation_days;
    double infectious_days;
    double base_cfr_pct;
    double severe_rate_pct;
    double asymptomatic_pct;
    double drug_resistance_pct;
    std::string pathogen_type;
    std::string transmission_mode;
    std::string mutation_rate;
    bool vaccine_available;
    std::string cure_status;
    int historical_dev_months;
    std::string key_interventions;
    std::string clinical_summary;
};

struct CountryPreset {
    std::string id;
    std::string iso_n3;
    std::string name;
    std::string region;
    double lat;
    double lon;
    double population;
    double density;
    double median_age;
    double urbanization_pct;
    double beds_per_1000;
    double healthcare_index;
    double sanitation_pct;
    double housing_crowding;
    double contact_factor;
    double travel_connectivity;
    double response_capacity;
    std::string climate;
};

struct SimulationConfig {
    std::string origin_country_id = "usa";
    bool multi_country = true;
    bool override_country_conditions = false;

    // Population & initial outbreak (used for origin override or custom/single mode)
    double population = 335000000.0;
    double initial_infected = 100.0;

    // Disease parameters
    std::string pathogen_type = "virus";
    std::string transmission_mode = "airborne";
    std::string mutation_rate = "moderate";
    double r0 = 2.8;
    double incubation_days = 5.2;
    double infectious_days = 7.0;
    double base_cfr_pct = 1.8;
    double severe_rate_pct = 12.0;
    double asymptomatic_pct = 35.0;
    double drug_resistance_pct = 0.0;

    // Country living, sanitary & resource parameters (for override/custom/single mode)
    double beds_per_1000 = 2.8;
    double healthcare_index = 81.0;
    double sanitation_pct = 98.0;
    double housing_crowding = 0.90;
    double contact_factor = 1.05;
    double travel_connectivity = 0.95;
    double median_age = 38.5;
    std::string climate = "temperate";

    // Interventions / policy levers
    double vaccine_coverage_pct = 0.0;
    double npi_stringency_pct = 0.0;
    double border_control_pct = 0.0;

    int simulation_days = 180;
    double dt = 0.2; // RK4 step in days
};

struct DailySnapshot {
    int day;
    long long S;
    long long E;
    long long I;
    long long R;
    long long D;
    double Rt;
    long long severe_cases;
    bool is_overloaded;
    long long daily_new_cases;
    long long daily_new_deaths;
    long long cumulative_cases;
};

struct CountrySimulationResult {
    CountryPreset profile;
    int arrival_day = -1; // -1 if never seeded
    double spreading_chance_pct = 0.0;
    double effective_r0 = 0.0;
    double sanitation_modifier = 1.0;
    double climate_modifier = 1.0;
    double living_modifier = 1.0;
    long long peak_infected = 0;
    int peak_day = 0;
    long long total_fatalities = 0;
    long long total_cumulative_cases = 0;
    double attack_rate_pct = 0.0;
    double effective_cfr_pct = 0.0;
    int healthcare_overload_days = 0;
    double final_rt = 0.0;
    std::vector<DailySnapshot> timeline;
};

struct DiseaseComparisonMatch {
    std::string id;
    std::string name;
    std::string pathogen_type;
    std::string transmission_mode;
    std::string cure_status;
    int historical_dev_months;
    double similarity_pct;
    double r0;
    double base_cfr_pct;
    double incubation_days;
    double infectious_days;
    double asymptomatic_pct;
    double drug_resistance_pct;
    std::string key_interventions;
    std::string clinical_summary;
};

struct ComparisonReport {
    std::string closest_overall_id;
    std::string closest_overall_name;
    double closest_overall_pct = 0.0;
    std::string spreads_like_name;
    double spreads_like_r0 = 0.0;
    std::string kills_like_name;
    double kills_like_cfr = 0.0;
    std::string stealth_like_name;
    double stealth_like_asymp = 0.0;
    int estimated_cure_months_min = 0;
    int estimated_cure_months_max = 0;
    std::string cure_estimate_summary;
    std::vector<DiseaseComparisonMatch> top_matches;
    std::vector<std::string> recommended_interventions;
};

struct SimulationSummary {
    long long peak_infected = 0;
    int peak_day = 0;
    long long total_fatalities = 0;
    long long total_cumulative_cases = 0;
    double attack_rate_pct = 0.0;
    double effective_cfr_pct = 0.0;
    double herd_immunity_threshold_pct = 0.0;
    int healthcare_overload_days = 0;
    double final_rt = 0.0;
    int countries_affected = 0;
    int total_countries = 0;
    double global_spread_risk_pct = 0.0;
};

struct SimulationResult {
    SimulationConfig config;
    SimulationSummary summary;
    std::vector<DailySnapshot> timeline; // Global aggregate (or single-country in single mode)
    std::vector<CountrySimulationResult> countries;
    ComparisonReport comparison;
};

class SEIRDSimulator {
public:
    explicit SEIRDSimulator(const SimulationConfig& config);
    SimulationResult run() const;

private:
    SimulationConfig cfg_;
};

// Rule-based deterministic comparison against the historical disease library
ComparisonReport compare_to_known_diseases(
    const SimulationConfig& cfg,
    int overload_days = 0,
    int countries_affected = 1
);

// Preset catalogs
const std::vector<DiseasePreset>& get_disease_presets();
const std::vector<CountryPreset>& get_country_presets();

// JSON Serialization & Parsing
std::string presets_to_json();
std::string comparison_to_json(const ComparisonReport& report);
std::string to_json(const SimulationResult& result);
SimulationConfig from_json(const std::string& json_str);

// Native HTTP Server
void start_api_server(int port = 8080);

} // namespace dmap
